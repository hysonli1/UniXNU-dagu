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
 * 路由见 kRoutes：/api/health、/api/list、/api/nodes、/api/node（写）、/api/ui/config、
 * /api/osd（悬浮窗配置与启停）、/api/mask、/api/logs/{kernel,crashes}、/api/stop。
 * 内核侧出口（kern.hw_mon_read / kern.hw_mon_log）的文本转换全部在 diagd_core.c 里，
 * 那部分可以在 macOS host 上直接跑单测；本文件只做 socket / sysctl 与崩溃日志 JSON 转义。
 *
 * 构建：见 scripts/dagu/userland/dagu-diag-userland.py（-target arm64-apple-ios17.0 -fobjc-arc）。
 */
#import <Foundation/Foundation.h>

#include <CommonCrypto/CommonDigest.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <objc/runtime.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <string>
#include <vector>

#include "diagd_core.h"

namespace {

const char *const kEnablePath = "/var/mobile/Media/diag/enable";
const char *const kCrashDir = "/var/mobile/Library/Logs/CrashReporter";
const char *const kMediaRoot = "/var/mobile/Media";
const char *const kStageRoot = "/var/mobile/Media/diag/_stage";
const char *const kTrustedDir = "/private/var/db/dagu";
const char *const kTrustedPath = "/private/var/db/dagu/trusted.tsv";
/* 随 boot.img 配套的 DaguDiag v2 精选首页布局；不存在时 App 静默回退内置默认配置。 */
const char *const kUiConfigPath = "/private/var/db/dagu/ui-config.json";
/* 悬浮窗：App 通过 /api/osd 读写 osd.json，并用 osd.enable 启停 dagu-osd。 */
const char *const kOsdConfigPath = "/var/mobile/Media/diag/osd.json";
const char *const kOsdEnablePath = "/var/mobile/Media/diag/osd.enable";
const char *const kOsdDaemonPath = "/usr/libexec/dagu-osd";
const char *const kContainerRoot = "/private/var/containers/Bundle/Application";
const char *const kContainerMeta = ".com.apple.mobile_container_manager.metadata.plist";
const char *const kCoreServicesDylib =
    "/System/Library/Frameworks/CoreServices.framework/CoreServices";
const char *const kMobileCoreServicesDylib =
    "/System/Library/Frameworks/MobileCoreServices.framework/MobileCoreServices";

constexpr int kDefaultPort = 8766;
constexpr unsigned kMaxConnections = 8;         /* 并发 pthread 上限 */
constexpr size_t kNodeBuffer = 64u * 1024u;     /* 与 HwMonSysctl 的 kOutCap 一致 */
constexpr size_t kNodeJson = 1024u * 1024u;     /* TSV 全转义的最坏膨胀 + 余量 */
constexpr size_t kLogBuffer = 68u * 1024u;      /* 64 KiB 正文 + 头 */
constexpr size_t kLogJson = 512u * 1024u;
constexpr size_t kMaskBuffer = 4096u;           /* kern.hw_mon_mask 的文本很小 */
constexpr size_t kMaskJson = 8192u;
constexpr int kSocketTimeoutSeconds = 5;
constexpr size_t kCrashReadMax = 512u * 1024u;
constexpr size_t kCrashListMax = 512u;
constexpr size_t kManifestMax = 256u * 1024u;
constexpr size_t kTrustedReadMax = 256u * 1024u;
constexpr size_t kTrustedJsonMax = 512u * 1024u;
constexpr size_t kMaxManifestFiles = 4096u;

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
/* /api/app/{install,uninstall,list} 与 trusted.tsv 的读改写串行化。 */
pthread_mutex_t g_app_lock = PTHREAD_MUTEX_INITIALIZER;
/* /api/osd 的配置写 + osd.enable 标记同步串行化。 */
pthread_mutex_t g_osd_lock = PTHREAD_MUTEX_INITIALIZER;

struct AppLockGuard {
    AppLockGuard() { (void)pthread_mutex_lock(&g_app_lock); }
    ~AppLockGuard() { (void)pthread_mutex_unlock(&g_app_lock); }
};

struct OsdLockGuard {
    OsdLockGuard() { (void)pthread_mutex_lock(&g_osd_lock); }
    ~OsdLockGuard() { (void)pthread_mutex_unlock(&g_osd_lock); }
};

/* ------------------------------------------------------------------ 小工具 */
const char *reason_phrase(int status)
{
    switch (status) {
    case 200: return "OK";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 409: return "Conflict";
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
/* 一次 kern.hw_mon_* 读取；成功返回 0，失败返回 errno 并把错误写进 err。 */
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

/* ------------------------------------------------------------------ App 安装 / 信任账本 辅助 */
bool write_all_fd(int fd, const char *data, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        const ssize_t n = write(fd, data + sent, len - sent);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        return false;
    }
    return true;
}

bool parent_dir_of(const char *path, char *out, size_t cap)
{
    const char *slash;
    size_t len;
    if (path == nullptr || out == nullptr || cap == 0u) return false;
    slash = strrchr(path, '/');
    if (slash == nullptr || slash == path) return false;
    len = (size_t)(slash - path);
    if (len == 0u || len >= cap) return false;
    memcpy(out, path, len);
    out[len] = '\0';
    return true;
}

/* 递归建目录：已存在的目录只校验类型，绝不改它的权限/属主；新建的目录设 mode 与 root:wheel。 */
bool ensure_dir(const char *path, mode_t mode)
{
    struct stat st;
    char parent[PATH_MAX];

    if (path == nullptr || path[0] != '/') return false;
    if (lstat(path, &st) == 0) return S_ISDIR(st.st_mode) ? true : false;
    if (errno != ENOENT) return false;
    if (parent_dir_of(path, parent, sizeof(parent)) && !ensure_dir(parent, mode)) return false;
    if (mkdir(path, mode) != 0) {
        if (errno != EEXIST) return false;
        if (lstat(path, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
        return true;
    }
    if (chmod(path, mode) != 0) return false;
    if (chown(path, 0, 0) != 0) return false;
    return true;
}

bool set_root_owner_mode(const char *path, mode_t mode)
{
    return chmod(path, mode) == 0 && chown(path, 0, 0) == 0;
}

/* 删树：只用 lstat，不跟随任何 symlink；ENOENT 视为成功。 */
bool remove_tree(const char *path)
{
    struct stat st;
    DIR *dir;
    struct dirent *entry;
    bool ok = true;

    if (path == nullptr || path[0] != '/') return false;
    if (lstat(path, &st) != 0) return errno == ENOENT;
    if (!S_ISDIR(st.st_mode)) return unlink(path) == 0;
    dir = opendir(path);
    if (dir == nullptr) return false;
    while ((entry = readdir(dir)) != nullptr) {
        char child[PATH_MAX];
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        if (snprintf(child, sizeof(child), "%s/%s", path, entry->d_name) >= (int)sizeof(child)) {
            ok = false;
            continue;
        }
        if (!remove_tree(child)) ok = false;
    }
    closedir(dir);
    if (ok && rmdir(path) != 0) return false;
    return ok;
}

/* 从 root（已 realpath 的目录）开始逐段 openat(O_NOFOLLOW)：任何一段是 symlink 都失败，
 * 最后返回一个常规文件 fd。root 里的父目录包含 symlink 也逃不出去。 */
int open_relative_nofollow(const char *root, const char *rel)
{
    int dirfd;
    const char *p = rel;

    if (root == nullptr || rel == nullptr || rel[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    dirfd = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dirfd < 0) return -1;
    while (*p != '\0') {
        const char *slash = strchr(p, '/');
        const size_t len = (slash != nullptr) ? (size_t)(slash - p) : strlen(p);
        char comp[NAME_MAX + 1];

        if (len == 0u || len >= sizeof(comp)) {
            close(dirfd);
            errno = EINVAL;
            return -1;
        }
        memcpy(comp, p, len);
        comp[len] = '\0';
        if (strcmp(comp, ".") == 0 || strcmp(comp, "..") == 0) {
            close(dirfd);
            errno = EINVAL;
            return -1;
        }
        if (slash != nullptr) {
            const int next = openat(dirfd, comp,
                                    O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            const int saved = errno;
            close(dirfd);
            if (next < 0) {
                errno = saved;
                return -1;
            }
            dirfd = next;
            p = slash + 1u;
            if (*p == '\0') {
                close(dirfd);
                errno = EINVAL;
                return -1;
            }
            continue;
        }
        {
            const int fd = openat(dirfd, comp, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            const int saved = errno;
            close(dirfd);
            if (fd < 0) errno = saved;
            return fd;
        }
    }
    close(dirfd);
    errno = EINVAL;
    return -1;
}

NSData *read_fd_data(int fd, size_t max, char *err, size_t err_cap)
{
    struct stat st;
    size_t want, got = 0;
    NSMutableData *data;

    if (fstat(fd, &st) != 0) {
        snprintf(err, err_cap, "fstat: %s", strerror(errno));
        return nil;
    }
    if (!S_ISREG(st.st_mode)) {
        snprintf(err, err_cap, "not a regular file");
        return nil;
    }
    if (st.st_size < 0 || (uint64_t)st.st_size > (uint64_t)max) {
        snprintf(err, err_cap, "file is larger than %zu bytes", max);
        return nil;
    }
    want = (size_t)st.st_size;
    data = [NSMutableData dataWithLength:want];
    if (data == nil) {
        snprintf(err, err_cap, "out of memory");
        return nil;
    }
    while (got < want) {
        const ssize_t n = read(fd, (char *)[data mutableBytes] + got, want - got);
        if (n > 0) {
            got += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            snprintf(err, err_cap, "read: %s", strerror(errno));
            return nil;
        }
        break;
    }
    if (got != want) {
        snprintf(err, err_cap, "short read (%zu of %zu bytes)", got, want);
        return nil;
    }
    return data;
}

bool sha256_fd_hex(int fd, char out_hex[65], char *err, size_t err_cap)
{
    static const char kHex[] = "0123456789abcdef";
    CC_SHA256_CTX ctx;
    char buf[65536];
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    size_t i;

    CC_SHA256_Init(&ctx);
    for (;;) {
        const ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0) {
            CC_SHA256_Update(&ctx, buf, (CC_LONG)n);
            continue;
        }
        if (n == 0) break;
        if (errno == EINTR) continue;
        snprintf(err, err_cap, "read: %s", strerror(errno));
        return false;
    }
    CC_SHA256_Final(digest, &ctx);
    for (i = 0; i < sizeof(digest); ++i) {
        out_hex[i * 2u] = kHex[digest[i] >> 4];
        out_hex[i * 2u + 1u] = kHex[digest[i] & 0x0f];
    }
    out_hex[64] = '\0';
    return true;
}

/* 源 fd -> 新文件（O_EXCL|O_NOFOLLOW），边写边算 SHA-256，并设 root:wheel + mode。 */
bool copy_fd_to_path(int srcfd, const char *dst, mode_t mode, char out_hex[65], char *err,
                     size_t err_cap)
{
    int dstfd;
    CC_SHA256_CTX ctx;
    char buf[65536];
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    static const char kHex[] = "0123456789abcdef";
    bool ok = true;
    int saved = 0;
    size_t i;

    dstfd = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (dstfd < 0) {
        snprintf(err, err_cap, "open %s: %s", dst, strerror(errno));
        return false;
    }
    CC_SHA256_Init(&ctx);
    for (;;) {
        const ssize_t n = read(srcfd, buf, sizeof(buf));
        if (n > 0) {
            CC_SHA256_Update(&ctx, buf, (CC_LONG)n);
            if (!write_all_fd(dstfd, buf, (size_t)n)) {
                saved = errno;
                snprintf(err, err_cap, "write %s: %s", dst, strerror(saved));
                ok = false;
                break;
            }
            continue;
        }
        if (n == 0) break;
        if (errno == EINTR) continue;
        saved = errno;
        snprintf(err, err_cap, "read %s: %s", dst, strerror(saved));
        ok = false;
        break;
    }
    if (ok) {
        CC_SHA256_Final(digest, &ctx);
        for (i = 0; i < sizeof(digest); ++i) {
            out_hex[i * 2u] = kHex[digest[i] >> 4];
            out_hex[i * 2u + 1u] = kHex[digest[i] & 0x0f];
        }
        out_hex[64] = '\0';
        if (fchmod(dstfd, mode) != 0 || fchown(dstfd, 0, 0) != 0 || fsync(dstfd) != 0) {
            saved = errno;
            snprintf(err, err_cap, "finalize %s: %s", dst, strerror(saved));
            ok = false;
        }
    }
    if (close(dstfd) != 0 && ok) {
        saved = errno;
        snprintf(err, err_cap, "close %s: %s", dst, strerror(saved));
        ok = false;
    }
    if (!ok) {
        (void)unlink(dst);
    }
    return ok;
}

bool parse_mode_value(id value, mode_t *out)
{
    long long m = -1;

    if ([value isKindOfClass:[NSNumber class]]) {
        m = [value longLongValue];
    } else if ([value isKindOfClass:[NSString class]]) {
        const char *text = [(NSString *)value UTF8String];
        char *end = nullptr;
        if (text == nullptr || text[0] == '\0') return false;
        errno = 0;
        if (text[0] == '0' && text[1] != '\0') {
            m = strtoll(text, &end, 8);
        } else {
            m = strtoll(text, &end, 10);
        }
        if (errno != 0 || end == text || *end != '\0') return false;
        if (m != 0755 && m != 0644) {
            errno = 0;
            end = nullptr;
            m = strtoll(text, &end, 8);
            if (errno != 0 || end == text || *end != '\0') return false;
        }
    } else {
        return false;
    }
    if (m == 0755) {
        *out = 0755;
        return true;
    }
    if (m == 0644) {
        *out = 0644;
        return true;
    }
    return false;
}

/* manifest.json -> 规范化字典 {files:[{path,mode,sha256}], cdhashes:[{path,cdhash,category}],
 * app_name:"<stem>.app"}。bundle_id 必须与请求一致；文件/路径/cdhash/mode 全部严格白名单。 */
NSDictionary *parse_manifest(NSData *data, NSString *bundle_id, char *err, size_t err_cap)
{
    NSError *json_error = nil;
    id root;
    NSDictionary *dict;
    NSString *manifest_id, *app_name;
    NSArray *files_in, *cdhashes_in;
    NSMutableArray *files, *cdhashes;
    NSMutableSet *paths, *cdpaths;
    char app_dir[DIAGD_MAX_APP_NAME + 1u];

    root = [NSJSONSerialization JSONObjectWithData:data options:0 error:&json_error];
    if (root == nil || ![root isKindOfClass:[NSDictionary class]]) {
        snprintf(err, err_cap, "manifest.json is not a JSON object");
        return nil;
    }
    dict = (NSDictionary *)root;
    manifest_id = dict[@"bundle_id"];
    if (![manifest_id isKindOfClass:[NSString class]] ||
        ![(NSString *)manifest_id isEqualToString:bundle_id]) {
        snprintf(err, err_cap, "manifest bundle_id does not match the request");
        return nil;
    }
    app_name = dict[@"app_name"];
    if (![app_name isKindOfClass:[NSString class]] ||
        !diagd_normalize_app_name([(NSString *)app_name UTF8String], app_dir, sizeof(app_dir))) {
        snprintf(err, err_cap, "manifest app_name is invalid");
        return nil;
    }
    files_in = dict[@"files"];
    cdhashes_in = dict[@"cdhashes"];
    if (![files_in isKindOfClass:[NSArray class]] || [files_in count] == 0u ||
        [files_in count] > kMaxManifestFiles) {
        snprintf(err, err_cap, "manifest files must be a non-empty array (max %zu)",
                 kMaxManifestFiles);
        return nil;
    }
    if (![cdhashes_in isKindOfClass:[NSArray class]] ||
        [cdhashes_in count] > DIAGD_MAX_CDHASHES) {
        snprintf(err, err_cap, "manifest cdhashes must be an array (max %u)",
                 (unsigned)DIAGD_MAX_CDHASHES);
        return nil;
    }

    files = [NSMutableArray array];
    paths = [NSMutableSet set];
    for (id item in files_in) {
        NSDictionary *entry;
        NSString *path, *sha;
        const char *path_c, *sha_c;
        mode_t mode = 0;
        if (![item isKindOfClass:[NSDictionary class]]) {
            snprintf(err, err_cap, "manifest files entry is not an object");
            return nil;
        }
        entry = (NSDictionary *)item;
        path = entry[@"path"];
        sha = entry[@"sha256"];
        if (![path isKindOfClass:[NSString class]] || ![sha isKindOfClass:[NSString class]]) {
            snprintf(err, err_cap, "manifest files entry needs string path/sha256");
            return nil;
        }
        path_c = [(NSString *)path UTF8String];
        sha_c = [(NSString *)sha UTF8String];
        if (path_c == nullptr || !diagd_valid_bundle_rel(path_c)) {
            snprintf(err, err_cap, "manifest file path is invalid");
            return nil;
        }
        if (sha_c == nullptr || !diagd_valid_hex64(sha_c)) {
            snprintf(err, err_cap, "manifest file sha256 is invalid");
            return nil;
        }
        if ([paths containsObject:path]) {
            snprintf(err, err_cap, "manifest lists the same file twice");
            return nil;
        }
        if (!parse_mode_value(entry[@"mode"], &mode)) {
            snprintf(err, err_cap, "manifest file mode must be 0755 or 0644");
            return nil;
        }
        [paths addObject:path];
        [files addObject:@{@"path": path, @"mode": @(mode),
                           @"sha256": [(NSString *)sha lowercaseString]}];
    }
    cdhashes = [NSMutableArray array];
    cdpaths = [NSMutableSet set];
    for (id item in cdhashes_in) {
        NSDictionary *entry;
        NSString *path, *cdhash;
        NSNumber *category;
        const char *cdhash_c;
        long long cat;
        if (![item isKindOfClass:[NSDictionary class]]) {
            snprintf(err, err_cap, "manifest cdhashes entry is not an object");
            return nil;
        }
        entry = (NSDictionary *)item;
        path = entry[@"path"];
        cdhash = entry[@"cdhash"];
        category = entry[@"category"];
        if (![path isKindOfClass:[NSString class]] ||
            ![cdhash isKindOfClass:[NSString class]] ||
            ![category isKindOfClass:[NSNumber class]]) {
            snprintf(err, err_cap, "manifest cdhashes entry needs path/cdhash/category");
            return nil;
        }
        if (![paths containsObject:path]) {
            snprintf(err, err_cap, "manifest cdhash names a file the manifest does not list");
            return nil;
        }
        if ([cdpaths containsObject:path]) {
            snprintf(err, err_cap, "manifest lists two cdhashes for the same file");
            return nil;
        }
        cdhash_c = [(NSString *)cdhash UTF8String];
        if (cdhash_c == nullptr || !diagd_valid_cdhash40(cdhash_c)) {
            snprintf(err, err_cap, "manifest cdhash is not 40 hex chars");
            return nil;
        }
        cat = [category longLongValue];
        if (cat < 0 || cat > 255) {
            snprintf(err, err_cap, "manifest cdhash category must be 0..255");
            return nil;
        }
        [cdpaths addObject:path];
        [cdhashes addObject:@{@"path": path, @"cdhash": [(NSString *)cdhash lowercaseString],
                              @"category": @(cat)}];
    }
    {
        NSMutableArray *final_files = [NSMutableArray array];
        for (NSDictionary *entry in files) {
            /* Mach-O 判定：manifest mode 已是 0755，或该路径在 cdhashes 里（两者任一即 0755）。 */
            const mode_t declared = (mode_t)[entry[@"mode"] intValue];
            const mode_t mode =
                (declared == 0755 || [cdpaths containsObject:entry[@"path"]]) ? 0755 : 0644;
            [final_files addObject:@{@"path": entry[@"path"], @"mode": @(mode),
                                     @"sha256": entry[@"sha256"]}];
        }
        return @{@"files": final_files, @"cdhashes": cdhashes,
                 @"app_name": [NSString stringWithUTF8String:app_dir]};
    }
}

bool read_trusted_ledger(char *buf, size_t cap, size_t *len_out, char *err, size_t err_cap)
{
    struct stat st;
    int fd;
    size_t want, got = 0;

    if (len_out != nullptr) *len_out = 0;
    if (buf == nullptr || cap == 0u) return false;
    buf[0] = '\0';
    fd = open(kTrustedPath, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        if (errno == ENOENT) return true;
        snprintf(err, err_cap, "open %s: %s", kTrustedPath, strerror(errno));
        return false;
    }
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        snprintf(err, err_cap, "%s is not a regular file", kTrustedPath);
        close(fd);
        return false;
    }
    if (st.st_size < 0 || (uint64_t)st.st_size >= (uint64_t)cap) {
        snprintf(err, err_cap, "%s is larger than %zu bytes", kTrustedPath, cap - 1u);
        close(fd);
        return false;
    }
    want = (size_t)st.st_size;
    while (got < want) {
        const ssize_t n = read(fd, buf + got, want - got);
        if (n > 0) {
            got += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            snprintf(err, err_cap, "read %s: %s", kTrustedPath, strerror(errno));
            close(fd);
            return false;
        }
        break;
    }
    close(fd);
    if (got != want) {
        snprintf(err, err_cap, "short read of %s", kTrustedPath);
        return false;
    }
    buf[got] = '\0';
    if (len_out != nullptr) *len_out = got;
    return true;
}

void parse_ledger_entries(const char *tsv, size_t len, std::vector<diagd_trusted_entry> &out)
{
    size_t pos = 0;
    while (pos < len) {
        size_t end = pos;
        size_t line_len, with_nl;
        diagd_trusted_entry entry;
        while (end < len && tsv[end] != '\n') ++end;
        line_len = end - pos;
        with_nl = (end < len) ? line_len + 1u : line_len;
        if (diagd_trusted_parse_line(tsv + pos, with_nl, &entry)) out.push_back(entry);
        pos = (end < len) ? end + 1u : end;
    }
}

bool ledger_has_cdhash(const char *tsv, size_t len, const char *cdhash)
{
    size_t pos = 0;
    while (pos < len) {
        size_t end = pos;
        size_t line_len, with_nl;
        diagd_trusted_entry entry;
        while (end < len && tsv[end] != '\n') ++end;
        line_len = end - pos;
        with_nl = (end < len) ? line_len + 1u : line_len;
        if (diagd_trusted_parse_line(tsv + pos, with_nl, &entry) &&
            strcmp(entry.cdhash, cdhash) == 0) {
            return true;
        }
        pos = (end < len) ? end + 1u : end;
    }
    return false;
}

/* /private/var/db/dagu/trusted.tsv 原子更新：临时文件写完 fsync，再 rename；绝不落到 Media。 */
bool write_trusted_ledger(const char *data, size_t len, char *err, size_t err_cap)
{
    char tmp[PATH_MAX];
    int fd, saved = 0;
    bool ok = true;

    if (!ensure_dir(kTrustedDir, 0755)) {
        snprintf(err, err_cap, "cannot create %s: %s", kTrustedDir, strerror(errno));
        return false;
    }
    if (!set_root_owner_mode(kTrustedDir, 0755)) {
        snprintf(err, err_cap, "cannot set owner/mode on %s: %s", kTrustedDir, strerror(errno));
        return false;
    }
    if (snprintf(tmp, sizeof(tmp), "%s.tmp.%d", kTrustedPath, (int)getpid()) >=
        (int)sizeof(tmp)) {
        snprintf(err, err_cap, "trusted.tsv temp path is too long");
        return false;
    }
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        snprintf(err, err_cap, "open %s: %s", tmp, strerror(errno));
        return false;
    }
    if (!write_all_fd(fd, data, len)) {
        saved = errno;
        ok = false;
    }
    if (ok && (fchmod(fd, 0644) != 0 || fchown(fd, 0, 0) != 0 || fsync(fd) != 0)) {
        saved = errno;
        ok = false;
    }
    if (close(fd) != 0 && ok) {
        saved = errno;
        ok = false;
    }
    if (!ok) {
        (void)unlink(tmp);
        snprintf(err, err_cap, "write %s: %s", tmp, strerror(saved));
        return false;
    }
    if (rename(tmp, kTrustedPath) != 0) {
        saved = errno;
        (void)unlink(tmp);
        snprintf(err, err_cap, "rename %s -> %s: %s", tmp, kTrustedPath, strerror(saved));
        return false;
    }
    {
        const int dfd = open(kTrustedDir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dfd >= 0) {
            (void)fsync(dfd);
            close(dfd);
        }
    }
    return true;
}

/* 通过 dlopen 找 LSApplicationWorkspace（iOS 17 位于 Frameworks/CoreServices）注册/注销 app bundle。
 * 注册优先走 iOS 16/17 lsd 实际接受的 registerApplicationDictionary:（与 TrollStore uicache 同源），
 * 失败时再退回 registerApplication:；注销走 unregisterApplication:。 */
bool ls_workspace_call(const char *app_path, const char *bundle_id, const char *container_path,
                       bool unregister)
{
    void *handle;
    Class cls;
    SEL default_sel;
    IMP default_imp;
    id (*default_fn)(id, SEL);
    id workspace;

    if (app_path == nullptr) return false;
    cls = NSClassFromString(@"LSApplicationWorkspace");
    if (cls == nil) {
        handle = dlopen(kCoreServicesDylib, RTLD_LAZY);
        if (handle == nullptr) handle = dlopen(kMobileCoreServicesDylib, RTLD_LAZY);
        if (handle == nullptr) {
            note("ls: dlopen CoreServices/MobileCoreServices failed: %s",
                 dlerror() != nullptr ? dlerror() : "?");
            return false;
        }
        cls = NSClassFromString(@"LSApplicationWorkspace");
    }
    if (cls == nil) {
        note("ls: LSApplicationWorkspace class not found");
        return false;
    }
    default_sel = sel_registerName("defaultWorkspace");
    default_imp = [cls methodForSelector:default_sel];
    if (default_imp == nullptr) return false;
    default_fn = reinterpret_cast<id (*)(id, SEL)>(default_imp);
    workspace = default_fn((id)cls, default_sel);
    if (workspace == nil) return false;

    if (!unregister) {
        SEL dict_sel = sel_registerName("registerApplicationDictionary:");
        if ([workspace respondsToSelector:dict_sel]) {
            NSString *nsAppPath = [NSString stringWithUTF8String:app_path];
            NSString *plistPath = [nsAppPath stringByAppendingPathComponent:@"Info.plist"];
            NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:plistPath];
            NSMutableDictionary *dict = [NSMutableDictionary dictionary];
            if ([info isKindOfClass:[NSDictionary class]]) {
                [dict addEntriesFromDictionary:info];
            }
            dict[@"ApplicationType"] = @"User";
            dict[@"Path"] = nsAppPath;
            if (container_path != nullptr && container_path[0] != '\0') {
                dict[@"Container"] = [NSString stringWithUTF8String:container_path];
            }
            if (bundle_id != nullptr && bundle_id[0] != '\0') {
                NSString *nsBid = [NSString stringWithUTF8String:bundle_id];
                dict[@"CFBundleIdentifier"] = nsBid;
                dict[@"CodeInfoIdentifier"] = nsBid;
            }
            dict[@"IsDeletable"] = @YES;
            dict[@"SignerIdentity"] = @"Apple iPhone OS Application Signing";
            IMP dict_imp = [workspace methodForSelector:dict_sel];
            if (dict_imp != nullptr) {
                BOOL (*dict_fn)(id, SEL, id) = reinterpret_cast<BOOL (*)(id, SEL, id)>(dict_imp);
                if (dict_fn(workspace, dict_sel, dict)) {
                    note("ls: registerApplicationDictionary ok for %s", app_path);
                    return true;
                }
                note("ls: registerApplicationDictionary returned NO for %s; trying registerApplication:",
                     app_path);
            }
        }
    }

    {
        SEL sel = sel_registerName(unregister ? "unregisterApplication:" : "registerApplication:");
        IMP imp = [workspace methodForSelector:sel];
        if (imp == nullptr) return false;
        BOOL (*fn)(id, SEL, id) = reinterpret_cast<BOOL (*)(id, SEL, id)>(imp);
        NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:app_path]];
        if (url == nil) return false;
        const bool ok = fn(workspace, sel, url) ? true : false;
        note("ls: %s -> %s (%s)", unregister ? "unregisterApplication:" : "registerApplication:",
             ok ? "YES" : "NO", app_path);
        return ok;
    }
}

/* 只删 app_path 的容器父目录 <ContainerRoot>/<UUID>，并确认它不是容器根自己。 */
bool remove_container_for_app_path(const char *app_path)
{
    char dir[PATH_MAX];
    const size_t root_len = strlen(kContainerRoot);
    const char *rest;
    const char *slash;
    size_t len;

    if (!diagd_valid_app_path(app_path)) return false;
    slash = strrchr(app_path, '/');
    if (slash == nullptr) return false;
    len = (size_t)(slash - app_path);
    if (len == 0u || len >= sizeof(dir)) return false;
    memcpy(dir, app_path, len);
    dir[len] = '\0';
    if (strncmp(dir, kContainerRoot, root_len) != 0 || dir[root_len] != '/') return false;
    rest = dir + root_len + 1u;
    if (rest[0] == '\0' || strchr(rest, '/') != nullptr) return false;
    return remove_tree(dir);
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
    const int rc = sysctl_read("kern.hw_mon_read", raw, &len, query,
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
    const int rc = sysctl_read("kern.hw_mon_log", raw, &len, query, strlen(query) + 1u,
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

/* ------------------------------------------------------------------ JSON 字符串转义
 * 崩溃日志列表/文件名来自文件系统，统一在这里做 JSON 转义。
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
    rc = sysctl_read("kern.hw_mon_list", raw, &len, nullptr, 0u, err, sizeof(err));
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

/* ------------------------------------------------------------------ /api/ui/config */
void handle_ui_config(int fd, const diagd_request *req, const char *req_body,
                      size_t req_body_len)
{
    char *content;
    size_t len = 0u;
    int rc;
    (void)req;
    (void)req_body;
    (void)req_body_len;

    content = static_cast<char *>(malloc(DIAGD_UI_CONFIG_MAX));
    if (content == nullptr) {
        send_error(fd, 500, "out of memory");
        return;
    }
    rc = diagd_read_ui_config(kUiConfigPath, content, DIAGD_UI_CONFIG_MAX, &len);
    if (rc == 0) {
        send_error(fd, 404, "ui-config.json not present");
    } else if (rc < 0) {
        send_error(fd, 500, "ui-config.json is not a readable regular file <= 128 KiB");
    } else {
        /* The file is already the dagu.app/2 layout JSON: return the bytes untouched. */
        send_json(fd, 200, content, len);
    }
    free(content);
}

/* ------------------------------------------------------------------ /api/osd */
bool osd_daemon_installed(void)
{
    return access(kOsdDaemonPath, X_OK) == 0;
}

bool osd_marker_present(void)
{
    return access(kOsdEnablePath, F_OK) == 0;
}

void send_osd_status(int fd, const diagd_osd_config *cfg)
{
    char json[4096];
    const size_t n = diagd_osd_status_json(cfg, osd_daemon_installed() ? 1 : 0,
                                           osd_marker_present() ? 1 : 0, json, sizeof(json));
    if (n == 0u) {
        send_error(fd, 500, "osd status JSON does not fit in the response buffer");
        return;
    }
    send_json(fd, 200, json, n);
}

void handle_osd(int fd, const diagd_request *req, const char *req_body, size_t req_body_len)
{
    if (strcmp(req->method, "GET") == 0) {
        diagd_osd_config cfg;

        if (diagd_osd_read_config(kOsdConfigPath, &cfg) < 0) {
            note("osd: %s is unreadable or too large, using defaults", kOsdConfigPath);
        }
        send_osd_status(fd, &cfg);
        return;
    }
    {
        OsdLockGuard lock;
        diagd_osd_config cfg;
        int enabled_present = 0;
        char err[256];

        if (req_body == nullptr || req_body_len == 0u) {
            send_error(fd, 400, "POST /api/osd needs a JSON object body");
            return;
        }
        if (diagd_osd_config_parse(req_body, req_body_len, &cfg, &enabled_present) != 0) {
            send_error(fd, 400,
                       "body must be a JSON object like {\"preset\":\"compact\",\"enabled\":true}");
            return;
        }
        if (diagd_osd_save(kOsdConfigPath, kOsdEnablePath, &cfg, enabled_present, err,
                           sizeof(err)) != 0) {
            note("osd: save failed: %s", err);
            send_error(fd, 500, err);
            return;
        }
        send_osd_status(fd, &cfg);
    }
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
        const int rc = sysctl_write("kern.hw_mon_write", request, strlen(request) + 1u, err,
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
    rc = sysctl_read("kern.hw_mon_mask", raw, &len, nullptr, 0u, err, err_cap);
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
        rc = sysctl_write("kern.hw_mon_mask", request, strlen(request) + 1u, err, sizeof(err));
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

/* ------------------------------------------------------------------ /api/app/install */
/* Plan-2：把 <stage>/manifest.json 描述的 app 容器装进 /private/var/containers/Bundle/Application，
 * 逐条写 kern.dagu_tc_add，登记 LSApplicationWorkspace，最后原子更新 trusted.tsv 并清 stage。
 * 任一步失败都回滚新容器与本次新加的 cdhash，返回 JSON 错误。 */
void handle_app_install(int fd, const diagd_request *req, const char *req_body,
                        size_t req_body_len)
{
    @autoreleasepool {
        AppLockGuard app_lock;
        char fail[512];
        int fail_status = 0;
        int fail_errno = 0;
        char stage_real[PATH_MAX] = "";
        char uuid_dir[PATH_MAX] = "";
        char app_path[PATH_MAX] = "";
        char uuid_text[64] = "";
        char added_hashes[DIAGD_MAX_CDHASHES][41];
        size_t added_n = 0;
        bool container_created = false;
        bool overwrite = false;
        bool old_exists = false;
        bool registered = false;
        uint64_t tc_type = 0x10u;
        const char *bundle_c = nullptr;
        const char *stage_c = nullptr;
        NSString *bundle_ns = nil;
        NSDictionary *manifest = nil;
        NSArray *files = nil;
        NSArray *cdhashes = nil;
        NSString *app_dir_name = nil;
        std::vector<char> old_buf(kTrustedReadMax + 1u);
        std::vector<char> new_buf((kTrustedReadMax * 2u) + 1u);
        std::vector<diagd_trusted_entry> old_entries;
        size_t old_len = 0, new_len = 0;
        char err[512];
        NSError *json_error = nil;
        id root;
        NSDictionary *body;
        id bundle_obj, stage_obj;

        (void)req;
        fail[0] = '\0';
        if (req_body == nullptr || req_body_len == 0u) {
            send_error(fd, 400, "POST /api/app/install needs a JSON body");
            return;
        }
        if (req_body_len > DIAGD_MAX_BODY) {
            send_error(fd, 400, "install body exceeds 2048 bytes");
            return;
        }
        root = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytes:req_body
                                                                       length:req_body_len]
                                               options:0
                                                 error:&json_error];
        if (root == nil || ![root isKindOfClass:[NSDictionary class]]) {
            send_error(fd, 400, "body must be a JSON object");
            return;
        }
        body = (NSDictionary *)root;
        bundle_obj = body[@"bundle_id"];
        stage_obj = body[@"stage"];
        if (![bundle_obj isKindOfClass:[NSString class]] ||
            [(NSString *)bundle_obj length] == 0u) {
            send_error(fd, 400, "body \"bundle_id\" must be a non-empty string");
            return;
        }
        if (![stage_obj isKindOfClass:[NSString class]] ||
            [(NSString *)stage_obj length] == 0u) {
            send_error(fd, 400, "body \"stage\" must be a non-empty string");
            return;
        }
        bundle_ns = (NSString *)bundle_obj;
        bundle_c = [bundle_ns UTF8String];
        stage_c = [(NSString *)stage_obj UTF8String];
        if (bundle_c == nullptr || !diagd_valid_bundle_id(bundle_c)) {
            send_error(fd, 400, "bundle_id must be 1..128 chars of [A-Za-z0-9._-] without \"..\"");
            return;
        }
        if (stage_c == nullptr || !diagd_valid_stage_rel(stage_c)) {
            send_error(fd, 400, "stage must start with diag/_stage/ and be a safe relative path");
            return;
        }
        {
            id ov = body[@"overwrite"];
            id tc = body[@"tc_type"];
            if (ov != nil) {
                if (![ov isKindOfClass:[NSNumber class]]) {
                    send_error(fd, 400, "body \"overwrite\" must be a JSON boolean");
                    return;
                }
                overwrite = [(NSNumber *)ov boolValue] ? true : false;
            }
            if (tc != nil) {
                long long value;
                if (![tc isKindOfClass:[NSNumber class]]) {
                    send_error(fd, 400, "body \"tc_type\" must be a JSON integer");
                    return;
                }
                value = [(NSNumber *)tc longLongValue];
                if (value < 0 || !diagd_valid_tc_type((uint64_t)value)) {
                    send_error(fd, 400, "tc_type must be a loadable type in 0x04..0x17");
                    return;
                }
                tc_type = (uint64_t)value;
            }
        }

        do {
            char stage_path[PATH_MAX];
            char root_real[PATH_MAX];
            size_t root_len;
            int mfd;
            NSData *manifest_data;

            if (snprintf(stage_path, sizeof(stage_path), "%s/%s", kMediaRoot, stage_c) >=
                (int)sizeof(stage_path)) {
                fail_status = 400;
                snprintf(fail, sizeof(fail), "stage path is too long");
                break;
            }
            if (realpath(stage_path, stage_real) == nullptr) {
                fail_status = 400;
                snprintf(fail, sizeof(fail), "stage %s not found: %s", stage_c, strerror(errno));
                break;
            }
            if (realpath(kStageRoot, root_real) == nullptr) {
                fail_status = 500;
                snprintf(fail, sizeof(fail), "cannot resolve %s: %s", kStageRoot, strerror(errno));
                break;
            }
            root_len = strlen(root_real);
            while (root_len > 1u && root_real[root_len - 1u] == '/') --root_len;
            root_real[root_len] = '\0';
            if (strncmp(stage_real, root_real, root_len) != 0 ||
                stage_real[root_len] != '/') {
                fail_status = 400;
                snprintf(fail, sizeof(fail), "stage escapes %s", kStageRoot);
                break;
            }
            mfd = open_relative_nofollow(stage_real, "manifest.json");
            if (mfd < 0) {
                fail_status = 400;
                snprintf(fail, sizeof(fail), "open manifest.json: %s", strerror(errno));
                break;
            }
            manifest_data = read_fd_data(mfd, kManifestMax, err, sizeof(err));
            close(mfd);
            if (manifest_data == nil) {
                fail_status = 400;
                snprintf(fail, sizeof(fail), "manifest.json: %s", err);
                break;
            }
            manifest = parse_manifest(manifest_data, bundle_ns, err, sizeof(err));
            if (manifest == nil) {
                fail_status = 400;
                snprintf(fail, sizeof(fail), "%s", err);
                break;
            }
            files = manifest[@"files"];
            cdhashes = manifest[@"cdhashes"];
            app_dir_name = manifest[@"app_name"];
            if (files == nil || cdhashes == nil || app_dir_name == nil) {
                fail_status = 500;
                snprintf(fail, sizeof(fail), "internal manifest normalization failed");
                break;
            }

            if (!read_trusted_ledger(old_buf.data(), old_buf.size(), &old_len, err,
                                     sizeof(err))) {
                fail_status = 500;
                snprintf(fail, sizeof(fail), "%s", err);
                break;
            }
            parse_ledger_entries(old_buf.data(), old_len, old_entries);
            for (const diagd_trusted_entry &entry : old_entries) {
                if (strcmp(entry.bundle_id, bundle_c) == 0) {
                    old_exists = true;
                    break;
                }
            }
            if (old_exists && !overwrite) {
                fail_status = 409;
                snprintf(fail, sizeof(fail),
                         "bundle_id %s is already installed (use overwrite=true)", bundle_c);
                break;
            }

            /* 逐文件：O_NOFOLLOW 逐段走 stage，并校验 manifest 的 sha256。 */
            for (NSDictionary *file in files) {
                const char *rel = [file[@"path"] UTF8String];
                const char *want = [file[@"sha256"] UTF8String];
                int sfd;
                struct stat sst;
                char got[65];
                if (rel == nullptr || want == nullptr) {
                    fail_status = 500;
                    snprintf(fail, sizeof(fail), "internal manifest entry is invalid");
                    break;
                }
                sfd = open_relative_nofollow(stage_real, rel);
                if (sfd < 0) {
                    fail_status = 400;
                    snprintf(fail, sizeof(fail), "open stage file %s: %s", rel, strerror(errno));
                    break;
                }
                if (fstat(sfd, &sst) != 0 || !S_ISREG(sst.st_mode)) {
                    close(sfd);
                    fail_status = 400;
                    snprintf(fail, sizeof(fail), "stage file %s is not a regular file", rel);
                    break;
                }
                if (!sha256_fd_hex(sfd, got, err, sizeof(err))) {
                    close(sfd);
                    fail_status = 400;
                    snprintf(fail, sizeof(fail), "stage file %s: %s", rel, err);
                    break;
                }
                close(sfd);
                if (strcasecmp(got, want) != 0) {
                    fail_status = 400;
                    snprintf(fail, sizeof(fail), "sha256 mismatch for %s", rel);
                    break;
                }
            }
            if (fail_status != 0) break;

            {
                NSString *uuid_ns = [[NSUUID UUID] UUIDString];
                const char *uuid_c = uuid_ns != nil ? [uuid_ns UTF8String] : nullptr;
                if (uuid_c == nullptr || strlen(uuid_c) >= sizeof(uuid_text)) {
                    fail_status = 500;
                    snprintf(fail, sizeof(fail), "cannot allocate container UUID");
                    break;
                }
                memcpy(uuid_text, uuid_c, strlen(uuid_c) + 1u);
                if (snprintf(uuid_dir, sizeof(uuid_dir), "%s/%s", kContainerRoot, uuid_text) >=
                        (int)sizeof(uuid_dir) ||
                    snprintf(app_path, sizeof(app_path), "%s/%s", uuid_dir,
                             [app_dir_name UTF8String]) >= (int)sizeof(app_path) ||
                    !diagd_valid_app_path(app_path)) {
                    fail_status = 500;
                    snprintf(fail, sizeof(fail), "computed app path is invalid");
                    break;
                }
                if (!ensure_dir(kContainerRoot, 0755) || !ensure_dir(uuid_dir, 0755)) {
                    fail_status = 500;
                    snprintf(fail, sizeof(fail), "cannot create container %s: %s", uuid_dir,
                             strerror(errno));
                    break;
                }
                container_created = true;
                if (!ensure_dir(app_path, 0755) || !set_root_owner_mode(uuid_dir, 0755) ||
                    !set_root_owner_mode(app_path, 0755)) {
                    fail_status = 500;
                    snprintf(fail, sizeof(fail), "cannot create %s: %s", app_path,
                             strerror(errno));
                    break;
                }

                for (NSDictionary *file in files) {
                    const char *rel = [file[@"path"] UTF8String];
                    const char *want = [file[@"sha256"] UTF8String];
                    const mode_t mode = (mode_t)[file[@"mode"] intValue];
                    char dst[PATH_MAX];
                    char parent[PATH_MAX];
                    char got[65];
                    int sfd;
                    if (rel == nullptr || want == nullptr ||
                        snprintf(dst, sizeof(dst), "%s/%s", app_path, rel) >=
                            (int)sizeof(dst)) {
                        fail_status = 500;
                        snprintf(fail, sizeof(fail), "destination path is too long");
                        break;
                    }
                    if (!parent_dir_of(dst, parent, sizeof(parent)) ||
                        !ensure_dir(parent, 0755)) {
                        fail_status = 500;
                        snprintf(fail, sizeof(fail), "cannot create %s: %s", parent,
                                 strerror(errno));
                        break;
                    }
                    sfd = open_relative_nofollow(stage_real, rel);
                    if (sfd < 0) {
                        fail_status = 500;
                        snprintf(fail, sizeof(fail), "open stage file %s: %s", rel,
                                 strerror(errno));
                        break;
                    }
                    if (!copy_fd_to_path(sfd, dst, mode, got, err, sizeof(err))) {
                        close(sfd);
                        fail_status = 500;
                        snprintf(fail, sizeof(fail), "%s", err);
                        break;
                    }
                    close(sfd);
                    if (strcasecmp(got, want) != 0) {
                        fail_status = 500;
                        snprintf(fail, sizeof(fail),
                                 "stage file %s changed while copying", rel);
                        break;
                    }
                }
                if (fail_status != 0) break;

                {
                    NSDictionary *meta = @{
                        @"MCMMetadataIdentifier": bundle_ns,
                        @"MCMMetadataUUID": uuid_ns,
                        @"MCMMetadataContentClass": @1,
                    };
                    NSError *plist_error = nil;
                    NSData *plist_data =
                        [NSPropertyListSerialization dataWithPropertyList:meta
                                                                   format:NSPropertyListBinaryFormat_v1_0
                                                                  options:0
                                                                    error:&plist_error];
                    char meta_path[PATH_MAX];
                    int meta_fd;
                    bool meta_ok;
                    int meta_saved = 0;
                    if (plist_data == nil) {
                        fail_status = 500;
                        snprintf(fail, sizeof(fail), "cannot encode container metadata plist");
                        break;
                    }
                    if (snprintf(meta_path, sizeof(meta_path), "%s/%s", uuid_dir,
                                 kContainerMeta) >= (int)sizeof(meta_path)) {
                        fail_status = 500;
                        snprintf(fail, sizeof(fail), "metadata path is too long");
                        break;
                    }
                    meta_fd = open(meta_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC |
                                                O_NOFOLLOW,
                                   0600);
                    if (meta_fd < 0) {
                        fail_status = 500;
                        snprintf(fail, sizeof(fail), "open %s: %s", meta_path, strerror(errno));
                        break;
                    }
                    meta_ok = write_all_fd(meta_fd, (const char *)[plist_data bytes],
                                           [plist_data length]);
                    if (meta_ok && (fchmod(meta_fd, 0644) != 0 || fchown(meta_fd, 0, 0) != 0 ||
                                    fsync(meta_fd) != 0)) {
                        meta_saved = errno;
                        meta_ok = false;
                    }
                    if (!meta_ok && meta_saved == 0) meta_saved = errno;
                    if (close(meta_fd) != 0 && meta_ok) {
                        meta_saved = errno;
                        meta_ok = false;
                    }
                    if (!meta_ok) {
                        fail_status = 500;
                        snprintf(fail, sizeof(fail), "write %s: %s", meta_path,
                                 strerror(meta_saved));
                        break;
                    }
                }
            }

            /* 逐条注入 trust cache：一行一次 sysctl，任一失败立即回滚。 */
            for (NSDictionary *item in cdhashes) {
                const char *hash = [item[@"cdhash"] UTF8String];
                const long long cat = [item[@"category"] longLongValue];
                char line[128];
                char tc_err[256];
                int n, rc;
                if (hash == nullptr) {
                    fail_status = 500;
                    snprintf(fail, sizeof(fail), "internal cdhash entry is invalid");
                    break;
                }
                n = snprintf(line, sizeof(line), "%s\t%lld\t0\t%llu\n", hash, cat,
                             (unsigned long long)tc_type);
                if (n <= 0 || (size_t)n >= sizeof(line)) {
                    fail_status = 500;
                    snprintf(fail, sizeof(fail), "cannot format tc_add line");
                    break;
                }
                rc = sysctl_write("kern.dagu_tc_add", line, (size_t)n, tc_err,
                                  sizeof(tc_err));
                if (rc != 0) {
                    fail_status = 500;
                    fail_errno = rc;
                    snprintf(fail, sizeof(fail), "%s", tc_err);
                    break;
                }
                if (!ledger_has_cdhash(old_buf.data(), old_len, hash)) {
                    bool dup = false;
                    for (size_t i = 0; i < added_n; ++i) {
                        if (strcmp(added_hashes[i], hash) == 0) {
                            dup = true;
                            break;
                        }
                    }
                    if (!dup && added_n < DIAGD_MAX_CDHASHES) {
                        memcpy(added_hashes[added_n], hash, 41u);
                        ++added_n;
                    }
                }
            }
            if (fail_status != 0) break;

            registered = ls_workspace_call(app_path, bundle_c, uuid_dir, false);
            if (!registered) note("app install: LSApplicationWorkspace registration returned false");

            new_len = diagd_trusted_remove(old_buf.data(), old_len, bundle_c, new_buf.data(),
                                           new_buf.size());
            if (new_len == DIAGD_LEDGER_ERROR) {
                fail_status = 500;
                snprintf(fail, sizeof(fail), "trusted.tsv is too large to update");
                break;
            }
            for (NSDictionary *item in cdhashes) {
                diagd_trusted_entry entry;
                const char *hash = [item[@"cdhash"] UTF8String];
                size_t updated;
                memset(&entry, 0, sizeof(entry));
                snprintf(entry.bundle_id, sizeof(entry.bundle_id), "%s", bundle_c);
                snprintf(entry.cdhash, sizeof(entry.cdhash), "%s", hash);
                entry.category = (unsigned)[item[@"category"] longLongValue];
                entry.flags = 0u;
                entry.tc_type = (unsigned)tc_type;
                snprintf(entry.app_path, sizeof(entry.app_path), "%s", app_path);
                updated = diagd_trusted_add(new_buf.data(), new_len, &entry, new_buf.data(),
                                            new_buf.size());
                if (updated == DIAGD_LEDGER_ERROR) {
                    fail_status = 500;
                    snprintf(fail, sizeof(fail), "trusted.tsv is too large to update");
                    break;
                }
                new_len = updated;
            }
            if (fail_status != 0) break;
            if (!write_trusted_ledger(new_buf.data(), new_len, err, sizeof(err))) {
                fail_status = 500;
                snprintf(fail, sizeof(fail), "%s", err);
                break;
            }
        } while (0);

        if (fail_status != 0) {
            if (registered && app_path[0] != '\0') {
                (void)ls_workspace_call(app_path, bundle_c, nullptr, true);
            }
            if (container_created && !remove_tree(uuid_dir)) {
                note("app install: rollback could not remove %s", uuid_dir);
            }
            for (size_t i = 0; i < added_n; ++i) {
                char tc_err[256];
                (void)sysctl_write("kern.dagu_tc_del", added_hashes[i],
                                   strlen(added_hashes[i]), tc_err, sizeof(tc_err));
            }
            note("app install failed (%d): %s", fail_status, fail);
            if (fail_errno != 0) {
                char json[1024];
                const size_t n = diagd_errno_json(fail_errno, fail, json, sizeof(json));
                send_json(fd, fail_status, json, n);
            } else {
                send_error(fd, fail_status, fail);
            }
            return;
        }
        /* 成功后的清理：旧容器先注销，再删目录；不再被新账本引用的旧 cdhash 摘链；最后删 stage。 */
        if (overwrite && old_exists) {
            for (const diagd_trusted_entry &entry : old_entries) {
                if (strcmp(entry.bundle_id, bundle_c) != 0) continue;
                (void)ls_workspace_call(entry.app_path, bundle_c, nullptr, true);
                if (!remove_container_for_app_path(entry.app_path)) {
                    note("app install: could not remove old container %s", entry.app_path);
                }
                if (!ledger_has_cdhash(new_buf.data(), new_len, entry.cdhash)) {
                    char tc_err[256];
                    const int rc = sysctl_write("kern.dagu_tc_del", entry.cdhash,
                                                strlen(entry.cdhash), tc_err, sizeof(tc_err));
                    if (rc != 0 && rc != ENOENT) {
                        note("app install: old tc_del %s: %s", entry.cdhash, tc_err);
                    }
                }
            }
            /* 旧路径注销可能按 bundle_id 连带移除了同 id 的记录：删完旧容器后再登记新路径。 */
            registered = ls_workspace_call(app_path, bundle_c, uuid_dir, false);
        }
        if (!remove_tree(stage_real)) {
            note("app install: could not remove stage %s: %s", stage_real, strerror(errno));
        }
        {
            NSMutableArray *hash_list = [NSMutableArray array];
            for (NSDictionary *item in cdhashes) [hash_list addObject:item[@"cdhash"]];
            NSDictionary *response = @{
                @"ok": @YES,
                @"bundle_id": bundle_ns,
                @"path": [NSString stringWithUTF8String:app_path],
                @"uuid": [NSString stringWithUTF8String:uuid_text],
                @"cdhashes": hash_list,
                @"registered": @(registered),
            };
            NSData *json_data = [NSJSONSerialization dataWithJSONObject:response
                                                                options:0
                                                                  error:NULL];
            if (json_data == nil) {
                send_error(fd, 500, "cannot encode install response");
                return;
            }
            note("app install: %s -> %s (%zu cdhash, registered=%d)", bundle_c, app_path,
                 (size_t)[cdhashes count], registered ? 1 : 0);
            send_json(fd, 200, (const char *)[json_data bytes], [json_data length]);
        }
    }
}

/* ------------------------------------------------------------------ /api/app/uninstall */
void handle_app_uninstall(int fd, const diagd_request *req, const char *req_body,
                          size_t req_body_len)
{
    @autoreleasepool {
        AppLockGuard app_lock;
        const char *bundle_c = nullptr;
        NSString *bundle_ns = nil;
        id root, bundle_obj;
        NSDictionary *body;
        NSError *json_error = nil;
        std::vector<char> old_buf(kTrustedReadMax + 1u);
        std::vector<char> new_buf((kTrustedReadMax * 2u) + 1u);
        std::vector<diagd_trusted_entry> entries;
        std::vector<std::string> hashes;
        size_t old_len = 0, new_len = 0;
        char app_path[DIAGD_MAX_APP_PATH] = "";
        char err[512];
        bool unregistered = false;
        bool tc_removed = true;

        (void)req;
        if (req_body == nullptr || req_body_len == 0u) {
            send_error(fd, 400, "POST /api/app/uninstall needs a JSON body");
            return;
        }
        root = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytes:req_body
                                                                       length:req_body_len]
                                               options:0
                                                 error:&json_error];
        if (root == nil || ![root isKindOfClass:[NSDictionary class]]) {
            send_error(fd, 400, "body must be a JSON object");
            return;
        }
        body = (NSDictionary *)root;
        bundle_obj = body[@"bundle_id"];
        if (![bundle_obj isKindOfClass:[NSString class]] ||
            [(NSString *)bundle_obj length] == 0u) {
            send_error(fd, 400, "body \"bundle_id\" must be a non-empty string");
            return;
        }
        bundle_ns = (NSString *)bundle_obj;
        bundle_c = [bundle_ns UTF8String];
        if (bundle_c == nullptr || !diagd_valid_bundle_id(bundle_c)) {
            send_error(fd, 400, "bundle_id must be 1..128 chars of [A-Za-z0-9._-] without \"..\"");
            return;
        }
        if (!read_trusted_ledger(old_buf.data(), old_buf.size(), &old_len, err,
                                 sizeof(err))) {
            send_error(fd, 500, err);
            return;
        }
        parse_ledger_entries(old_buf.data(), old_len, entries);
        for (const diagd_trusted_entry &entry : entries) {
            bool seen = false;
            if (strcmp(entry.bundle_id, bundle_c) != 0) continue;
            if (app_path[0] == '\0') snprintf(app_path, sizeof(app_path), "%s", entry.app_path);
            for (const std::string &hash : hashes) {
                if (hash == entry.cdhash) {
                    seen = true;
                    break;
                }
            }
            if (!seen) hashes.push_back(std::string(entry.cdhash));
        }
        if (app_path[0] == '\0') {
            send_error(fd, 404, "bundle_id is not installed");
            return;
        }
        unregistered = ls_workspace_call(app_path, bundle_c, nullptr, true);
        for (const std::string &hash : hashes) {
            char tc_err[256];
            const int rc = sysctl_write("kern.dagu_tc_del", hash.c_str(), hash.size(), tc_err,
                                        sizeof(tc_err));
            if (rc != 0 && rc != ENOENT) {
                tc_removed = false;
                note("app uninstall: tc_del %s: %s", hash.c_str(), tc_err);
            }
        }
        if (!remove_container_for_app_path(app_path)) {
            char message[512];
            snprintf(message, sizeof(message), "could not remove container for %s", app_path);
            send_error(fd, 500, message);
            return;
        }
        new_len = diagd_trusted_remove(old_buf.data(), old_len, bundle_c, new_buf.data(),
                                       new_buf.size());
        if (new_len == DIAGD_LEDGER_ERROR) {
            send_error(fd, 500, "trusted.tsv is too large to update");
            return;
        }
        if (!write_trusted_ledger(new_buf.data(), new_len, err, sizeof(err))) {
            send_error(fd, 500, err);
            return;
        }
        {
            NSMutableArray *hash_list = [NSMutableArray array];
            for (const std::string &hash : hashes) {
                [hash_list addObject:[NSString stringWithUTF8String:hash.c_str()]];
            }
            NSDictionary *response = @{
                @"ok": @YES,
                @"bundle_id": bundle_ns,
                @"path": [NSString stringWithUTF8String:app_path],
                @"removed": @YES,
                @"unregistered": @(unregistered),
                @"tc_removed": @(tc_removed),
                @"cdhashes": hash_list,
            };
            NSData *json_data = [NSJSONSerialization dataWithJSONObject:response
                                                                options:0
                                                                  error:NULL];
            if (json_data == nil) {
                send_error(fd, 500, "cannot encode uninstall response");
                return;
            }
            note("app uninstall: %s (%s)", bundle_c, app_path);
            send_json(fd, 200, (const char *)[json_data bytes], [json_data length]);
        }
    }
}

/* ------------------------------------------------------------------ /api/app/list */
void handle_app_list(int fd, const diagd_request *req, const char *req_body, size_t req_body_len)
{
    @autoreleasepool {
        AppLockGuard app_lock;
        std::vector<char> tsv(kTrustedReadMax + 1u);
        std::vector<char> json(kTrustedJsonMax + 1u);
        size_t len = 0;
        char err[512];
        size_t n;

        (void)req;
        (void)req_body;
        (void)req_body_len;
        if (!read_trusted_ledger(tsv.data(), tsv.size(), &len, err, sizeof(err))) {
            send_error(fd, 500, err);
            return;
        }
        n = diagd_trusted_json(tsv.data(), len, json.data(), json.size());
        if (n == DIAGD_LEDGER_ERROR) {
            send_error(fd, 500, "trusted.tsv is too large or has too many entries");
            return;
        }
        send_json(fd, 200, json.data(), n);
    }
}

/* ------------------------------------------------------------------ 路由表 */
const Route kRoutes[] = {
    { "/api/health", handle_health, kGet },
    { "/api/nodes", handle_nodes, kGet },
    { "/api/list", handle_list, kGet },
    { "/api/ui/config", handle_ui_config, kGet },
    { "/api/osd", handle_osd, kGet | kPost },
    { "/api/node", handle_node_write, kPost },
    { "/api/mask", handle_mask, kGet | kPost },
    { "/api/logs/kernel", handle_logs_kernel, kGet },
    { "/api/logs/crashes", handle_logs_crashes, kGet },
    { "/api/stop", handle_stop, kPost },
    { "/api/app/install", handle_app_install, kPost },
    { "/api/app/uninstall", handle_app_uninstall, kPost },
    { "/api/app/list", handle_app_list, kGet },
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
    /* iPadOS launchd 默认给未知 daemon 仅 ~6 MiB Jetsam 上限，读取大 .ips 崩溃日志
     * （单文件上限 512 KiB，叠加基础堆与 socket 缓冲）会触碰 per-process-limit 被
     * SIGKILL；本守护进程以 root 运行，用 XNU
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
    note("listening on 127.0.0.1:%d (pid %d, version %s, enable flag %s)", port, (int)getpid(),
         DIAGD_VERSION, kEnablePath);

    serve_loop();

    const int last = g_listen;
    g_listen = -1;
    if (last >= 0) close(last);
    note("stopped");
    return 0;
}
