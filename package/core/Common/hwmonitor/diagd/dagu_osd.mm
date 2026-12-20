// SPDX-License-Identifier: BSD-2-Clause-Patent
/* dagu-osd —— dagu 板内独立轻量全局透明悬浮窗守护进程。
 *
 * 设计对齐真机验证通过的 _work/tools/dagu-osd-probe/dagu_osd_probe.m：
 *   - 用 QuartzCore 私有 CADisplay / CAContext（remoteContextWithOptions:）直接拿主 display
 *     的合成上下文，level = 1000000 全局置顶，kCAContextIgnoresHitTest 触摸穿透；
 *   - 根 CALayer 不接收触摸、非不透明、圆角裁剪，半透明深色背景 + 细亮边；
 *   - 用 CoreGraphics/CoreText 按物理像素 1:1 把指标文字画进位图作为 layer.contents；
 *   - 每 200 ms 轮询 /var/mobile/Media/diag/osd.json 的 mtime 与 osd.enable 标记：
 *     配置改动立即生效；标记被删除或收到 SIGTERM/SIGINT 时立即 invalidate 并 exit(0)。
 *
 * 指标来自本机 dagu-diagd：GET 127.0.0.1:8766/api/nodes（map.path -> value）。
 * 方向来自 sensor.motion.orient（p / ud / ll / lr）；刚启动缺失时发一次
 * POST /api/mask {"group":"sensor","mask":3} 打开 sensor DETAIL，期间保持上次方向（默认 p）。
 * 频点统一用 MHz；三档排布：极简单值 / 紧凑合并值 / 完整 2×4 CPU 逐核网格 + 硬件全览。
 * 完整档缺 sensor.tsens.cpu0 时也会补开 sensor DETAIL（5s 冷却防抖）。
 *
 * 构建：package/core/Common/hwmonitor/diagd/build-diag-daemons.sh
 * （-target arm64-apple-ios17.0 / -O2 -g0 / --pagesize 4096 / ad-hoc / dagu-osd-entitlements.plist）。
 */
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>

#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/vm_statistics.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

/* ---- 私有类最小声明（SDK 无 CAContext.h / CADisplay.h） ---- */
@interface CADisplay : NSObject
+ (CADisplay *)mainDisplay;
- (unsigned int)displayId;
- (CGRect)bounds;
@end

/* CALayer 私有属性 allowsHitTesting（不在公开头文件），避免改 SDK 头。 */
@interface CALayer (DaguOsdPrivate)
- (void)setAllowsHitTesting:(BOOL)flag;
@end

@interface CAContext : NSObject
+ (instancetype)remoteContextWithOptions:(NSDictionary *)options;
@property (nonatomic) float level;
@property (nonatomic, strong) CALayer *layer;
@property (nonatomic, readonly) unsigned int contextId;
- (void)invalidate;
@end

static const char *const kConfigPathC = "/var/mobile/Media/diag/osd.json";
static const char *const kEnablePathC = "/var/mobile/Media/diag/osd.enable";
static NSString *const kConfigPath = @"/var/mobile/Media/diag/osd.json";
static const uint16_t kDiagdPort = 8766;
static const int kHttpTimeoutMs = 250;
/* 逐核 TSENS 节点缺失时补开 sensor DETAIL 的最小重试间隔（防抖，避免每轮 POST）。 */
static const uint64_t kSensorMaskRetryMs = 5000u;

static volatile sig_atomic_t g_stop = 0;

/* ------------------------------------------------------------------ 配置 */
typedef struct {
    BOOL enabled;
    int preset;              /* 0 = minimal, 1 = compact, 2 = standard */
    double scale;            /* [0.75, 2.0] */
    double opacity;          /* [0.30, 0.95] */
    double x;                /* [0.0, 1.0] */
    double y;                /* [0.0, 1.0] */
    BOOL followRotation;
    int refreshHz;           /* 1 | 2 | 5 | 10 | 20（1s/500ms/200ms/100ms/50ms） */
    BOOL showFps;
    BOOL showCpu;
    BOOL showGpu;
    BOOL showVpu;
    BOOL showPower;
    BOOL showMem;
} OsdConfig;

static void OsdConfigDefaults(OsdConfig *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->enabled = NO;
    cfg->preset = 1;
    cfg->scale = 1.25;
    cfg->opacity = 0.78;
    cfg->x = 0.03;
    cfg->y = 0.04;
    cfg->followRotation = YES;
    cfg->refreshHz = 1;
    cfg->showFps = YES;
    cfg->showCpu = YES;
    cfg->showGpu = YES;
    cfg->showVpu = YES;
    cfg->showPower = YES;
    cfg->showMem = NO;
}

/* refreshHz 统一吸附到最近档位：1 | 2 | 5 | 10 | 20，与 diagd_core.c 的
 * osd_refresh_hz_snap 保持逐条一致。 */
static int OsdSnapRefreshHz(double d)
{
    if (!isfinite(d)) return 1;
    if (d < 1.5) return 1;
    if (d < 3.5) return 2;
    if (d < 7.5) return 5;
    if (d < 15.0) return 10;
    return 20;
}

static void OsdConfigNormalize(OsdConfig *cfg)
{
    if (cfg->preset < 0 || cfg->preset > 2) cfg->preset = 1;
    if (!isfinite(cfg->scale)) cfg->scale = 1.25;
    if (cfg->scale < 0.75) cfg->scale = 0.75;
    if (cfg->scale > 2.0) cfg->scale = 2.0;
    if (!isfinite(cfg->opacity)) cfg->opacity = 0.78;
    if (cfg->opacity < 0.30) cfg->opacity = 0.30;
    if (cfg->opacity > 0.95) cfg->opacity = 0.95;
    if (!isfinite(cfg->x)) cfg->x = 0.03;
    if (cfg->x < 0.0) cfg->x = 0.0;
    if (cfg->x > 1.0) cfg->x = 1.0;
    if (!isfinite(cfg->y)) cfg->y = 0.04;
    if (cfg->y < 0.0) cfg->y = 0.0;
    if (cfg->y > 1.0) cfg->y = 1.0;
    cfg->refreshHz = OsdSnapRefreshHz((double)cfg->refreshHz);
    cfg->enabled = cfg->enabled ? YES : NO;
    cfg->followRotation = cfg->followRotation ? YES : NO;
    cfg->showFps = cfg->showFps ? YES : NO;
    cfg->showCpu = cfg->showCpu ? YES : NO;
    cfg->showGpu = cfg->showGpu ? YES : NO;
    cfg->showVpu = cfg->showVpu ? YES : NO;
    cfg->showPower = cfg->showPower ? YES : NO;
    cfg->showMem = cfg->showMem ? YES : NO;
}

static BOOL DictDouble(NSDictionary *dict, NSString *key, double *out)
{
    id value = dict[key];
    if ([value isKindOfClass:[NSNumber class]]) {
        *out = [value doubleValue];
        return YES;
    }
    return NO;
}

static BOOL DictBool(NSDictionary *dict, NSString *key, BOOL *out)
{
    id value = dict[key];
    if ([value isKindOfClass:[NSNumber class]]) {
        *out = [value boolValue];
        return YES;
    }
    if ([value isKindOfClass:[NSString class]]) {
        if ([value isEqualToString:@"true"]) {
            *out = YES;
            return YES;
        }
        if ([value isEqualToString:@"false"]) {
            *out = NO;
            return YES;
        }
    }
    return NO;
}

/* 每次读取都从默认值起步，非法字段/非法 JSON 静默兜底（daemon 已在写入时校验）。 */
static void LoadConfig(OsdConfig *out)
{
    OsdConfig cfg;
    double d = 0.0;
    BOOL b = NO;
    id preset;

    OsdConfigDefaults(&cfg);
    NSData *data = [NSData dataWithContentsOfFile:kConfigPath];
    if (data != nil) {
        id obj = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
        if ([obj isKindOfClass:[NSDictionary class]]) {
            NSDictionary *dict = (NSDictionary *)obj;
            if (DictBool(dict, @"enabled", &b)) cfg.enabled = b;
            preset = dict[@"preset"];
            if ([preset isKindOfClass:[NSString class]]) {
                if ([preset isEqualToString:@"minimal"]) cfg.preset = 0;
                else if ([preset isEqualToString:@"compact"]) cfg.preset = 1;
                else if ([preset isEqualToString:@"standard"]) cfg.preset = 2;
            }
            if (DictDouble(dict, @"scale", &d)) cfg.scale = d;
            if (DictDouble(dict, @"opacity", &d)) cfg.opacity = d;
            if (DictDouble(dict, @"x", &d)) cfg.x = d;
            if (DictDouble(dict, @"y", &d)) cfg.y = d;
            if (DictBool(dict, @"followRotation", &b)) cfg.followRotation = b;
            if (DictDouble(dict, @"refreshHz", &d)) cfg.refreshHz = OsdSnapRefreshHz(d);
            if (DictBool(dict, @"showFps", &b)) cfg.showFps = b;
            if (DictBool(dict, @"showCpu", &b)) cfg.showCpu = b;
            if (DictBool(dict, @"showGpu", &b)) cfg.showGpu = b;
            if (DictBool(dict, @"showVpu", &b)) cfg.showVpu = b;
            if (DictBool(dict, @"showPower", &b)) cfg.showPower = b;
            if (DictBool(dict, @"showMem", &b)) cfg.showMem = b;
        }
    }
    OsdConfigNormalize(&cfg);
    *out = cfg;
}

static void StatConfigStamp(struct timespec *out)
{
    struct stat st;

    if (stat(kConfigPathC, &st) != 0) {
        out->tv_sec = -1;
        out->tv_nsec = -1;
        return;
    }
    out->tv_sec = st.st_mtimespec.tv_sec;
    out->tv_nsec = st.st_mtimespec.tv_nsec;
}

/* ------------------------------------------------------------------ 指标 */
typedef struct {
    BOOL hasFps;
    BOOL hasFrame;
    BOOL hasCpuTemp;
    BOOL hasCpuFreq;
    BOOL hasCpuZoneTemp;
    BOOL hasCoreFreq[8];
    BOOL hasCoreTemp[8];
    BOOL hasGpuFreq;
    BOOL hasGpuTemp;
    BOOL hasVpuFreq;
    BOOL hasVpuTemp;
    BOOL hasSoc;
    BOOL hasPower;
    BOOL hasMemUsed;
    BOOL hasMemTotal;
    double fps;
    double frameMs;
    double cpuTemp;          /* °C */
    double cpuFreq;          /* MHz */
    double cpuZoneTemp;      /* °C（sensor.tsens.cpu zone） */
    double coreFreq[8];      /* MHz（cpu.0..7.freq_mhz） */
    double coreTemp[8];      /* °C（sensor.tsens.cpu0..7） */
    double gpuFreq;          /* MHz */
    double gpuTemp;          /* °C */
    double vpuFreq;          /* MHz */
    double vpuTemp;          /* °C */
    double soc;              /* % */
    double watts;            /* W */
    double memUsedGb;
    double memTotalGb;
} OsdMetrics;

static BOOL ValueNumber(id value, double *out)
{
    if ([value isKindOfClass:[NSNumber class]]) {
        double parsed = [value doubleValue];
        if (!isfinite(parsed)) return NO;
        *out = parsed;
        return YES;
    }
    if ([value isKindOfClass:[NSString class]]) {
        NSScanner *scanner = [NSScanner scannerWithString:(NSString *)value];
        double parsed = 0.0;
        if ([scanner scanDouble:&parsed] && scanner.isAtEnd && isfinite(parsed)) {
            *out = parsed;
            return YES;
        }
    }
    return NO;
}

/* 最小本地 HTTP/1.1 客户端：只连 127.0.0.1:8766，Connection: close，带 250ms 读写超时。
 * 不用 NSURLSession，避免在无 runloop 的守护进程里引入额外依赖与线程。 */
static NSData *LocalHttpRequest(const char *method, const char *path, const char *body,
                                size_t body_len, int timeout_ms)
{
    char header[512];
    int header_len;
    int fd;
    int flags;
    NSMutableData *response;
    NSData *separator;
    NSRange header_range;
    NSString *status_line;
    struct sockaddr_in addr;
    struct timeval tv;
    size_t sent = 0;

    if (method == NULL || path == NULL) return nil;
    if (body_len > 0u) {
        header_len = snprintf(header, sizeof(header),
                              "%s %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                              "Connection: close\r\nContent-Type: application/json\r\n"
                              "Content-Length: %zu\r\n\r\n",
                              method, path, (unsigned)kDiagdPort, body_len);
    } else {
        header_len = snprintf(header, sizeof(header),
                              "%s %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nConnection: close\r\n\r\n",
                              method, path, (unsigned)kDiagdPort);
    }
    if (header_len <= 0 || (size_t)header_len >= sizeof(header)) return nil;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return nil;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kDiagdPort);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    flags = fcntl(fd, F_GETFL, 0);
    (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 && errno != EINPROGRESS) {
        (void)close(fd);
        return nil;
    }
    {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        if (poll(&pfd, 1, timeout_ms) <= 0) {
            (void)close(fd);
            return nil;
        }
        {
            int so_error = 0;
            socklen_t so_len = sizeof(so_error);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_error, &so_len) != 0 ||
                so_error != 0) {
                (void)close(fd);
                return nil;
            }
        }
    }
    (void)fcntl(fd, F_SETFL, flags);
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    while (sent < (size_t)header_len) {
        const ssize_t n = write(fd, header + sent, (size_t)header_len - sent);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        (void)close(fd);
        return nil;
    }
    for (size_t sent_body = 0; sent_body < body_len;) {
        const ssize_t n = write(fd, body + sent_body, body_len - sent_body);
        if (n > 0) {
            sent_body += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        (void)close(fd);
        return nil;
    }

    response = [NSMutableData data];
    for (;;) {
        char buf[4096];
        const ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0) {
            [response appendBytes:buf length:(NSUInteger)n];
            if (response.length > 256u * 1024u) break;
            continue;
        }
        if (n == 0) break;
        if (errno == EINTR) continue;
        break;
    }
    (void)close(fd);
    if (response.length < 12u) return nil;
    separator = [@"\r\n\r\n" dataUsingEncoding:NSASCIIStringEncoding];
    header_range = [response rangeOfData:separator
                                 options:0
                                   range:NSMakeRange(0, response.length)];
    if (header_range.location == NSNotFound) return nil;
    status_line = [[NSString alloc] initWithBytes:response.bytes
                                           length:header_range.location
                                         encoding:NSISOLatin1StringEncoding];
    if (status_line == nil || ![status_line hasPrefix:@"HTTP/1.1 200"]) return nil;
    return [response subdataWithRange:NSMakeRange(header_range.location + header_range.length,
                                                  response.length - header_range.location -
                                                      header_range.length)];
}

/* 读 /api/nodes 的 map（path -> 数值或字符串）。 */
static NSDictionary *FetchNodeMap(void)
{
    NSData *data = LocalHttpRequest("GET", "/api/nodes", NULL, 0u, kHttpTimeoutMs);
    id obj;
    id map;

    if (data == nil || data.length == 0u) return nil;
    obj = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    if (![obj isKindOfClass:[NSDictionary class]]) return nil;
    map = ((NSDictionary *)obj)[@"map"];
    if (![map isKindOfClass:[NSDictionary class]]) return nil;
    return (NSDictionary *)map;
}

/* 刚启动时 sensor.motion.orient 可能不在节点表里：请求一次 sensor DETAIL mask 3。 */
static void RequestSensorDetailMask(void)
{
    static const char kBody[] = "{\"group\":\"sensor\",\"mask\":3}";
    (void)LocalHttpRequest("POST", "/api/mask", kBody, sizeof(kBody) - 1u, kHttpTimeoutMs);
}

static NSString *OrientationFromMap(NSDictionary *map)
{
    id value = map[@"sensor.motion.orient"];
    NSString *text;

    if (![value isKindOfClass:[NSString class]]) return nil;
    text = [(NSString *)value lowercaseString];
    if ([text isEqualToString:@"p"] || [text isEqualToString:@"portrait"]) return @"p";
    if ([text isEqualToString:@"ud"] || [text isEqualToString:@"portraitupsidedown"]) return @"ud";
    if ([text isEqualToString:@"ll"] || [text isEqualToString:@"landscapeleft"]) return @"ll";
    if ([text isEqualToString:@"lr"] || [text isEqualToString:@"landscaperight"]) return @"lr";
    return nil;
}

/* 与 App 侧 SystemProbe.swift readMemory() 完全一致：
 *   total = sysctlbyname("hw.memsize")；
 *   used  = min(total, (active + wire + compressor_page_count) * vm_kernel_page_size)。
 * 返回 total（即使 host_statistics64 失败也保留 sysctl 拿到的总内存），成功采样 used 时返回 YES。 */
static uint64_t ReadPhysicalMemoryTotal(void)
{
    uint64_t total = 0;
    size_t len = sizeof(total);

    if (sysctlbyname("hw.memsize", &total, &len, NULL, 0) != 0) return 0;
    return total;
}

static BOOL ReadMachMemory(uint64_t *outUsed, uint64_t *outTotal)
{
    const uint64_t total = ReadPhysicalMemoryTotal();
    vm_statistics64_data_t stats;
    mach_msg_type_number_t count;
    kern_return_t kr;
    uint64_t pageSize;
    uint64_t usedPages;
    uint64_t used;

    if (outTotal != NULL) *outTotal = total;
    if (outUsed != NULL) *outUsed = 0;

    memset(&stats, 0, sizeof(stats));
    count = (mach_msg_type_number_t)(sizeof(stats) / sizeof(integer_t));
    kr = host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&stats, &count);
    if (kr != KERN_SUCCESS) return NO;

    pageSize = (uint64_t)vm_kernel_page_size;
    if (pageSize == 0) {
        const long sysPage = sysconf(_SC_PAGESIZE);
        pageSize = sysPage > 0 ? (uint64_t)sysPage : 16384u;
    }
    usedPages = (uint64_t)stats.active_count + (uint64_t)stats.wire_count +
                (uint64_t)stats.compressor_page_count;
    used = usedPages * pageSize;
    if (total > 0 && used > total) used = total;
    if (outUsed != NULL) *outUsed = used;
    return YES;
}

static void ParseMetrics(NSDictionary *map, OsdMetrics *outMetrics)
{
    OsdMetrics m;
    double value = 0.0;
    double mv = 0.0;
    double ma = 0.0;
    uint64_t machUsed = 0;
    uint64_t machTotal = 0;
    const BOOL machOk = ReadMachMemory(&machUsed, &machTotal);

    memset(&m, 0, sizeof(m));

    if (ValueNumber(map[@"disp.fps"], &value)) {
        m.hasFps = YES;
        m.fps = value;
    } else if (ValueNumber(map[@"disp.panel.hz"], &value)) {
        m.hasFps = YES;
        m.fps = value;
    }
    if (ValueNumber(map[@"disp.frame_us"], &value)) {
        m.hasFrame = YES;
        m.frameMs = value / 1000.0;
    }

    for (NSString *key in map) {
        id raw = map[key];
        if (![key isKindOfClass:[NSString class]]) continue;
        if (!ValueNumber(raw, &value)) continue;
        if ([key isEqualToString:@"sensor.tsens.cpu"]) {
            m.hasCpuZoneTemp = YES;
            m.cpuZoneTemp = value / 1000.0;
        } else if ([key hasPrefix:@"sensor.tsens.cpu"] && key.length == 17u) {
            const unichar c = [key characterAtIndex:16u];
            if (c >= '0' && c <= '7') {
                const int core = (int)(c - '0');
                m.hasCoreTemp[core] = YES;
                m.coreTemp[core] = value / 1000.0;
            }
        } else if ([key hasPrefix:@"cpu."] && [key hasSuffix:@".freq_mhz"] &&
                   key.length == 14u) {
            const unichar c = [key characterAtIndex:4u];
            if (c >= '0' && c <= '7') {
                const int core = (int)(c - '0');
                m.hasCoreFreq[core] = YES;
                m.coreFreq[core] = value;
            }
        }
    }

    /* 逐核 TSENS 缺失的回退到 zone 节点；同时汇总 8 核最大温度/最大频点供电极简/紧凑档。 */
    for (int core = 0; core < 8; ++core) {
        if (!m.hasCoreTemp[core] && m.hasCpuZoneTemp) {
            m.hasCoreTemp[core] = YES;
            m.coreTemp[core] = m.cpuZoneTemp;
        }
        if (m.hasCoreTemp[core] && (!m.hasCpuTemp || m.coreTemp[core] > m.cpuTemp)) {
            m.hasCpuTemp = YES;
            m.cpuTemp = m.coreTemp[core];
        }
        if (m.hasCoreFreq[core] && (!m.hasCpuFreq || m.coreFreq[core] > m.cpuFreq)) {
            m.hasCpuFreq = YES;
            m.cpuFreq = m.coreFreq[core];
        }
    }

    if (ValueNumber(map[@"gpu.freq_mhz"], &value)) {
        m.hasGpuFreq = YES;
        m.gpuFreq = value;
    }
    if (ValueNumber(map[@"sensor.tsens.gpu"], &value)) {
        m.hasGpuTemp = YES;
        m.gpuTemp = value / 1000.0;
    }
    if (ValueNumber(map[@"vpu.freq_mhz"], &value)) {
        m.hasVpuFreq = YES;
        m.vpuFreq = value;
    } else if (ValueNumber(map[@"video.freq_mhz"], &value)) {
        m.hasVpuFreq = YES;
        m.vpuFreq = value;
    }
    if (ValueNumber(map[@"sensor.tsens.video"], &value)) {
        m.hasVpuTemp = YES;
        m.vpuTemp = value / 1000.0;
    }
    if (ValueNumber(map[@"power.battery.soc"], &value)) {
        m.hasSoc = YES;
        m.soc = value;
    }
    if (ValueNumber(map[@"power.battery.voltage_mv"], &mv) &&
        ValueNumber(map[@"power.battery.current_ma"], &ma)) {
        m.hasPower = YES;
        /* mV * mA = 1e-6 W；电流可能带符号，按绝对值显示功耗。 */
        m.watts = fabs(mv * ma) / 1000000.0;
    }

    /* ---- MEM：Mach 主来源（不依赖 /api/nodes）；失败时退到内核节点 mem.free_kb / mem.wired_kb。 */
    if (machOk && machTotal > 0) {
        m.hasMemUsed = YES;
        m.memUsedGb = (double)machUsed / 1073741824.0;
        m.hasMemTotal = YES;
        m.memTotalGb = (double)machTotal / 1073741824.0;
    } else {
        double freeKb = 0.0;
        double wiredKb = 0.0;
        const BOOL hasFree = ValueNumber(map[@"mem.free_kb"], &freeKb) && freeKb >= 0.0;
        const BOOL hasWired = ValueNumber(map[@"mem.wired_kb"], &wiredKb) && wiredKb >= 0.0;
        const double totalGb = machTotal > 0 ? (double)machTotal / 1073741824.0 : 0.0;

        if (machTotal > 0) {
            m.hasMemTotal = YES;
            m.memTotalGb = totalGb;
        }
        if (hasFree && machTotal > 0) {
            double usedGb = totalGb - freeKb / 1048576.0;
            if (usedGb < 0.0) usedGb = 0.0;
            m.hasMemUsed = YES;
            m.memUsedGb = usedGb;
        } else if (hasWired) {
            m.hasMemUsed = YES;
            m.memUsedGb = wiredKb / 1048576.0;
            if (!m.hasMemTotal && hasFree) {
                m.hasMemTotal = YES;
                m.memTotalGb = m.memUsedGb + freeKb / 1048576.0;
            }
        }
    }
    *outMetrics = m;
}

/* ------------------------------------------------------------------ 竖排卡片渲染 */
typedef enum {
    OsdLevelNormal = 0,
    OsdLevelWarning = 1,
    OsdLevelCritical = 2,
} OsdLevel;

typedef struct {
    double widthPt;
    double rowHeightPt;
    double rowGapPt;
    double padXPt;
    double padYPt;
    double fontPt;
    double cornerPt;
} OsdPresetMetrics;

/* 逻辑点基准参数（与 App 侧竖排卡片几何一致，物理像素 = pt * 2.0 * scale）。 */
static void PresetMetricsFor(int preset, OsdPresetMetrics *out)
{
    switch (preset) {
    case 0:
        out->widthPt = 132.0;
        out->rowHeightPt = 20.0;
        out->rowGapPt = 2.0;
        out->padXPt = 10.0;
        out->padYPt = 7.0;
        out->fontPt = 11.5;
        out->cornerPt = 10.0;
        break;
    case 2:
        out->widthPt = 296.0;
        out->rowHeightPt = 22.0;
        out->rowGapPt = 3.0;
        out->padXPt = 11.0;
        out->padYPt = 8.0;
        out->fontPt = 11.5;
        out->cornerPt = 12.0;
        break;
    default:
        out->widthPt = 212.0;
        out->rowHeightPt = 22.0;
        out->rowGapPt = 3.0;
        out->padXPt = 11.0;
        out->padYPt = 8.0;
        out->fontPt = 12.0;
        out->cornerPt = 11.0;
        break;
    }
}

@interface OsdRow : NSObject
@property (nonatomic, copy) NSString *label;
@property (nonatomic, copy) NSString *value;
@property (nonatomic, assign) OsdLevel level;
/* 完整档 CPU 2×4 逐核网格：一个 OsdRow 承载左右两个核（如 C0/C4）。 */
@property (nonatomic, assign) BOOL isCorePair;
@property (nonatomic, copy) NSString *leftLabel;
@property (nonatomic, copy) NSString *leftValue;
@property (nonatomic, assign) OsdLevel leftLevel;
@property (nonatomic, assign) int leftCluster;   /* 0=little(C0..3) 1=big(C4..6) 2=prime(C7) */
@property (nonatomic, copy) NSString *rightLabel;
@property (nonatomic, copy) NSString *rightValue;
@property (nonatomic, assign) OsdLevel rightLevel;
@property (nonatomic, assign) int rightCluster;
@end

@implementation OsdRow
@end

static void AddRow(NSMutableArray<OsdRow *> *rows, NSString *label, NSString *value,
                   OsdLevel level)
{
    OsdRow *row = [[OsdRow alloc] init];
    row.label = label;
    row.value = value.length > 0 ? value : @"--";
    row.level = level;
    [rows addObject:row];
}

static NSString *TempText(double celsius)
{
    return [NSString stringWithFormat:@"%.0f°C", celsius];
}

static NSString *FreqMHzText(BOOL has, double mhz)
{
    if (!has || !isfinite(mhz) || mhz <= 0.0) return nil;
    return [NSString stringWithFormat:@"%.0fMHz", mhz];
}

static OsdLevel TempLevel(BOOL has, double celsius)
{
    if (!has || !isfinite(celsius)) return OsdLevelNormal;
    if (celsius >= 80.0) return OsdLevelCritical;
    if (celsius >= 65.0) return OsdLevelWarning;
    return OsdLevelNormal;
}

static NSString *JoinText(NSArray<NSString *> *parts, NSString *separator)
{
    if (parts.count == 0) return @"--";
    return [parts componentsJoinedByString:separator];
}

/* 逐核文本（完整档 CPU 网格）：如 "1804MHz 39°C"，缺一项显另一项，全缺 "--"。 */
static NSString *CoreValueText(const OsdMetrics *m, int core)
{
    NSMutableArray<NSString *> *parts = [NSMutableArray array];
    NSString *freq = FreqMHzText(m->hasCoreFreq[core], m->coreFreq[core]);
    if (freq != nil) [parts addObject:freq];
    if (m->hasCoreTemp[core]) [parts addObject:TempText(m->coreTemp[core])];
    return JoinText(parts, @" ");
}

/* 0 = little(C0..3), 1 = big(C4..6), 2 = prime(C7)。 */
static int ClusterForCore(int core)
{
    if (core <= 3) return 0;
    if (core <= 6) return 1;
    return 2;
}

/* 每项指标独占一行，顺序固定 FPS/CPU/GPU/VPU/PWR/MEM；全关时显示 1 行 "OSD  --"。
 * 极简单值 / 紧凑合并值 / 完整 2×4 CPU 逐核网格 + 硬件全览。 */
static NSArray<OsdRow *> *BuildRows(const OsdConfig *cfg, const OsdMetrics *m)
{
    NSMutableArray<OsdRow *> *rows = [NSMutableArray array];
    NSString *const dotSep = @" · ";

    if (cfg->showFps) {
        OsdLevel level = OsdLevelNormal;
        NSString *value = @"--";
        if (m->hasFps && isfinite(m->fps)) {
            if (m->fps < 35.0) level = OsdLevelCritical;
            else if (m->fps < 60.0) level = OsdLevelWarning;
            if (cfg->preset == 0) {
                value = [NSString stringWithFormat:@"%.0f", m->fps];
            } else if (m->hasFrame && isfinite(m->frameMs)) {
                value = [NSString stringWithFormat:@"%.0f fps · %.1fms", m->fps, m->frameMs];
            } else {
                value = [NSString stringWithFormat:@"%.0f fps", m->fps];
            }
        }
        AddRow(rows, @"FPS", value, level);
    }

    if (cfg->showCpu) {
        OsdLevel level = TempLevel(m->hasCpuTemp, m->cpuTemp);
        if (cfg->preset == 2) {
            /* 方案 A：2×4 逐核网格，配对 (0,4)/(1,5)/(2,6)/(3,7)。 */
            for (int pair = 0; pair < 4; ++pair) {
                const int leftCore = pair;
                const int rightCore = pair + 4;
                OsdRow *row = [[OsdRow alloc] init];
                row.isCorePair = YES;
                row.label = pair == 0 ? @"CPU" : @"";
                row.value = @"";
                row.level = OsdLevelNormal;
                row.leftLabel = [NSString stringWithFormat:@"C%d", leftCore];
                row.leftValue = CoreValueText(m, leftCore);
                row.leftLevel = TempLevel(m->hasCoreTemp[leftCore], m->coreTemp[leftCore]);
                row.leftCluster = ClusterForCore(leftCore);
                row.rightLabel = [NSString stringWithFormat:@"C%d", rightCore];
                row.rightValue = CoreValueText(m, rightCore);
                row.rightLevel = TempLevel(m->hasCoreTemp[rightCore], m->coreTemp[rightCore]);
                row.rightCluster = ClusterForCore(rightCore);
                [rows addObject:row];
            }
        } else if (cfg->preset == 0) {
            NSString *value = FreqMHzText(m->hasCpuFreq, m->cpuFreq);
            if (value == nil && m->hasCpuTemp) value = TempText(m->cpuTemp);
            AddRow(rows, @"CPU", value, level);
        } else {
            NSMutableArray<NSString *> *parts = [NSMutableArray array];
            NSString *freq = FreqMHzText(m->hasCpuFreq, m->cpuFreq);
            if (freq != nil) [parts addObject:freq];
            if (m->hasCpuTemp) [parts addObject:TempText(m->cpuTemp)];
            AddRow(rows, @"CPU", JoinText(parts, dotSep), level);
        }
    }

    if (cfg->showGpu) {
        OsdLevel level = TempLevel(m->hasGpuTemp, m->gpuTemp);
        NSString *value = nil;
        if (cfg->preset == 0) {
            value = FreqMHzText(m->hasGpuFreq, m->gpuFreq);
            if (value == nil && m->hasGpuTemp) value = TempText(m->gpuTemp);
        } else {
            NSMutableArray<NSString *> *parts = [NSMutableArray array];
            NSString *freq = FreqMHzText(m->hasGpuFreq, m->gpuFreq);
            if (freq != nil) [parts addObject:freq];
            if (m->hasGpuTemp) [parts addObject:TempText(m->gpuTemp)];
            value = JoinText(parts, dotSep);
        }
        AddRow(rows, @"GPU", value, level);
    }

    if (cfg->showVpu) {
        OsdLevel level = TempLevel(m->hasVpuTemp, m->vpuTemp);
        NSString *value = nil;
        if (cfg->preset == 0) {
            value = FreqMHzText(m->hasVpuFreq, m->vpuFreq);
            if (value == nil && m->hasVpuTemp) value = TempText(m->vpuTemp);
        } else {
            NSMutableArray<NSString *> *parts = [NSMutableArray array];
            NSString *freq = FreqMHzText(m->hasVpuFreq, m->vpuFreq);
            if (freq != nil) [parts addObject:freq];
            if (m->hasVpuTemp) [parts addObject:TempText(m->vpuTemp)];
            value = JoinText(parts, dotSep);
        }
        AddRow(rows, @"VPU", value, level);
    }

    if (cfg->showPower) {
        NSString *soc = m->hasSoc ? [NSString stringWithFormat:@"%.0f%%", m->soc] : nil;
        NSString *watts = m->hasPower ? [NSString stringWithFormat:@"%.1fW", m->watts] : nil;
        NSString *value = nil;
        if (cfg->preset == 0) {
            value = watts != nil ? watts : soc;
        } else {
            NSMutableArray<NSString *> *parts = [NSMutableArray array];
            if (soc != nil) [parts addObject:soc];
            if (watts != nil) [parts addObject:watts];
            value = JoinText(parts, dotSep);
        }
        AddRow(rows, @"PWR", value, OsdLevelNormal);
    }

    if (cfg->showMem) {
        NSString *value = nil;
        if (cfg->preset == 0) {
            if (m->hasMemUsed) {
                value = [NSString stringWithFormat:@"%.1fG", m->memUsedGb];
            } else if (m->hasMemTotal) {
                value = [NSString stringWithFormat:@"%.1fG", m->memTotalGb];
            }
        } else {
            if (m->hasMemUsed && m->hasMemTotal) {
                value = [NSString stringWithFormat:@"%.1f / %.1f GiB", m->memUsedGb,
                                                           m->memTotalGb];
            } else if (m->hasMemUsed) {
                value = [NSString stringWithFormat:@"%.1f GiB", m->memUsedGb];
            } else if (m->hasMemTotal) {
                value = [NSString stringWithFormat:@"%.1f GiB", m->memTotalGb];
            }
        }
        AddRow(rows, @"MEM", value, OsdLevelNormal);
    }

    if (rows.count == 0) {
        AddRow(rows, @"OSD", @"--", OsdLevelNormal);
    }
    return rows;
}

/* 脏检查 key：每行文本 + 颜色等级；CPU 逐核网格必须把左右核字段全部纳入。 */
static NSString *BuildRowsKey(NSArray<OsdRow *> *rows)
{
    NSMutableString *key = [NSMutableString string];
    for (OsdRow *row in rows) {
        if (row.isCorePair) {
            [key appendFormat:@"P|%@|%@|%ld|L:%@|%@|%ld|%d|R:%@|%@|%ld|%d\n",
                              row.label, row.value, (long)row.level,
                              row.leftLabel, row.leftValue, (long)row.leftLevel,
                              row.leftCluster,
                              row.rightLabel, row.rightValue, (long)row.rightLevel,
                              row.rightCluster];
        } else {
            [key appendFormat:@"%@|%@|%ld\n", row.label, row.value, (long)row.level];
        }
    }
    return key;
}

static CGColorRef CreateLabelColor(NSString *label)
{
    if ([label isEqualToString:@"FPS"]) return CGColorCreateGenericRGB(0.50, 1.00, 0.64, 1.0);
    if ([label isEqualToString:@"CPU"]) return CGColorCreateGenericRGB(0.48, 0.90, 1.00, 1.0);
    if ([label isEqualToString:@"GPU"]) return CGColorCreateGenericRGB(0.58, 0.77, 1.00, 1.0);
    if ([label isEqualToString:@"VPU"]) return CGColorCreateGenericRGB(0.79, 0.68, 1.00, 1.0);
    if ([label isEqualToString:@"PWR"]) return CGColorCreateGenericRGB(1.00, 0.84, 0.46, 1.0);
    if ([label isEqualToString:@"MEM"]) return CGColorCreateGenericRGB(0.86, 0.89, 0.95, 1.0);
    return CGColorCreateGenericRGB(0.70, 0.85, 0.95, 1.0);
}

static CGColorRef CreateLevelColor(OsdLevel level)
{
    switch (level) {
    case OsdLevelCritical:
        return CGColorCreateGenericRGB(1.00, 0.34, 0.34, 1.0);
    case OsdLevelWarning:
        return CGColorCreateGenericRGB(1.00, 0.72, 0.22, 1.0);
    default:
        return CGColorCreateGenericRGB(0.95, 0.97, 1.00, 1.0);
    }
}

/* 簇色核标签：little / big / prime。 */
static CGColorRef CreateClusterColor(int cluster)
{
    switch (cluster) {
    case 0:
        return CGColorCreateGenericRGB(0.48, 0.90, 1.00, 1.0);
    case 1:
        return CGColorCreateGenericRGB(0.42, 0.72, 1.00, 1.0);
    default:
        return CGColorCreateGenericRGB(1.00, 0.80, 0.36, 1.0);
    }
}

static CGFloat MeasureText(NSString *text, CTFontRef font)
{
    NSDictionary *attrs = @{ (id)kCTFontAttributeName : (__bridge id)font };
    NSAttributedString *attr =
        [[NSAttributedString alloc] initWithString:text attributes:attrs];
    CTLineRef line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)attr);
    CGFloat width;

    if (line == NULL) return 0.0;
    width = (CGFloat)CTLineGetTypographicBounds(line, NULL, NULL, NULL);
    CFRelease(line);
    return width;
}

static CTLineRef CreateTextLine(NSString *text, CTFontRef font, CGColorRef color,
                                CGFloat *outWidth)
{
    NSDictionary *attrs = @{
        (id)kCTFontAttributeName : (__bridge id)font,
        (id)kCTForegroundColorAttributeName : (__bridge id)color,
    };
    NSAttributedString *attr =
        [[NSAttributedString alloc] initWithString:text attributes:attrs];
    CTLineRef line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)attr);

    if (line == NULL) return NULL;
    if (outWidth != NULL) {
        *outWidth = (CGFloat)CTLineGetTypographicBounds(line, NULL, NULL, NULL);
    }
    return line;
}

/* 按物理像素 1:1 画浮窗内容位图（原点左下角；文字基线按像素坐标算，正向不倒置）。 */
static CGImageRef CreateContentImage(const OsdConfig *cfg, NSArray<OsdRow *> *rows,
                                     CGFloat width, CGFloat height)
{
    const size_t w = (size_t)ceil(width);
    const size_t h = (size_t)ceil(height);
    const CGFloat unit = 2.0 * (CGFloat)cfg->scale;
    OsdPresetMetrics pm;
    CGFloat padX;
    CGFloat padY;
    CGFloat rowH;
    CGFloat rowGap;
    CGFloat fontPx;
    CGFloat contentW;
    CGFloat contentH;
    CGFloat contentTop;
    NSUInteger n;
    CTFontRef labelFont = NULL;
    CTFontRef valueFont = NULL;
    CGFloat labelCol = 0.0;
    CGFloat gap;
    CGFloat valueLeft;
    CGFloat valueRight;
    CGFloat valueCol;
    CGColorSpaceRef space = NULL;
    CGContextRef context = NULL;
    CGImageRef image = NULL;
    NSArray<NSString *> *allLabels;
    NSUInteger i;

    if (w < 1u || h < 1u || w > 4096u || h > 4096u) return NULL;
    if (rows.count == 0) return NULL;

    PresetMetricsFor(cfg->preset, &pm);
    padX = (CGFloat)pm.padXPt * unit;
    padY = (CGFloat)pm.padYPt * unit;
    rowH = (CGFloat)pm.rowHeightPt * unit;
    rowGap = (CGFloat)pm.rowGapPt * unit;
    fontPx = (CGFloat)pm.fontPt * unit;
    contentW = width - 2.0 * padX;
    if (contentW < 16.0) return NULL;

    /* 极端夹紧（屏幕过小）时把行高/字号等比例收进可用高度，正常尺寸不触发。 */
    n = rows.count;
    {
        const CGFloat availH = height - 2.0 * padY;
        const CGFloat naturalH = (CGFloat)n * rowH + (CGFloat)(n - 1u) * rowGap;
        if (availH > 0.0 && naturalH > availH) {
            CGFloat fit = availH / naturalH;
            if (fit < 0.25) fit = 0.25;
            rowH *= fit;
            rowGap *= fit;
            fontPx *= fit;
            if (fontPx < 5.0) fontPx = 5.0;
        }
    }
    contentH = (CGFloat)n * rowH + (CGFloat)(n - 1u) * rowGap;
    contentTop = (height - contentH) / 2.0;
    if (contentTop < 0.0) contentTop = 0.0;

    labelFont = CTFontCreateWithName(CFSTR("Helvetica-Bold"), fontPx, NULL);
    if (labelFont == NULL) labelFont = CTFontCreateWithName(CFSTR("Menlo-Bold"), fontPx, NULL);
    valueFont = CTFontCreateWithName(CFSTR("Menlo-Bold"), fontPx, NULL);
    if (valueFont == NULL) valueFont = CTFontCreateWithName(CFSTR("Helvetica-Bold"), fontPx, NULL);
    if (labelFont == NULL || valueFont == NULL) goto done;

    /* 固定标签列宽：按全部候选标签的最大宽度计算，所有行左侧对齐、右侧起点一致。 */
    allLabels = @[ @"FPS", @"CPU", @"GPU", @"VPU", @"PWR", @"MEM", @"OSD" ];
    for (NSString *label in allLabels) {
        const CGFloat labelWidth = MeasureText(label, labelFont);
        if (labelWidth > labelCol) labelCol = labelWidth;
    }
    labelCol = ceil(labelCol) + 1.0;
    gap = round(fontPx * 0.42);
    if (gap < 2.0) gap = 2.0;
    valueLeft = padX + labelCol + gap;
    valueRight = width - padX;
    valueCol = valueRight - valueLeft;
    if (valueCol < 4.0) goto done;

    space = CGColorSpaceCreateDeviceRGB();
    context = CGBitmapContextCreate(NULL, w, h, 8, 0, space,
                                    kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(space);
    space = NULL;
    if (context == NULL) goto done;
    CGContextSetShouldAntialias(context, true);
    CGContextSetAllowsAntialiasing(context, true);
    CGContextSetTextMatrix(context, CGAffineTransformIdentity);

    /* standard 预设：行间极淡 1px 分隔线 rgba(1,1,1,0.10)。 */
    if (cfg->preset == 2 && n > 1u && rowGap >= 2.0) {
        CGColorRef separator = CGColorCreateGenericRGB(1.0, 1.0, 1.0, 0.10);
        if (separator != NULL) {
            CGContextSetFillColorWithColor(context, separator);
            for (i = 0; i + 1u < n; ++i) {
                /* CPU 逐核矩阵内部行之间不画横线，让 4 行成块。 */
                if (rows[i].isCorePair && rows[i + 1u].isCorePair) continue;
                const CGFloat yTop = contentTop + (CGFloat)i * (rowH + rowGap) + rowH +
                                     rowGap / 2.0;
                const CGFloat y = floor(height - yTop - 0.5);
                CGContextFillRect(context, CGRectMake(padX, y, width - 2.0 * padX, 1.0));
            }
            CGColorRelease(separator);
        }
    }

    for (i = 0; i < n; ++i) {
        OsdRow *row = rows[i];
        const CGFloat rowTop = contentTop + (CGFloat)i * (rowH + rowGap);
        if (row.isCorePair) {
            const CGFloat ascent = CTFontGetAscent(labelFont);
            const CGFloat descent = CTFontGetDescent(labelFont);
            const CGFloat baseline =
                height - (rowTop + (rowH - (ascent + descent)) / 2.0 + ascent);

            /* 左侧 tag 栏：仅首行（label 非空）绘制 "CPU"，其余行留空。 */
            if (row.label.length > 0) {
                CGColorRef labelColor = CreateLabelColor(row.label);
                if (labelColor != NULL) {
                    CTLineRef labelLine = CreateTextLine(row.label, labelFont, labelColor, NULL);
                    if (labelLine != NULL) {
                        CGContextSetTextPosition(context, padX, baseline);
                        CTLineDraw(labelLine, context);
                        CFRelease(labelLine);
                    }
                    CGColorRelease(labelColor);
                }
            }

            /* 右侧区域平分两列，中间 1px 细竖线（白色 alpha 0.10）。 */
            {
                const CGFloat centerX = valueLeft + valueCol / 2.0;
                CGColorRef divider = CGColorCreateGenericRGB(1.0, 1.0, 1.0, 0.10);
                if (divider != NULL) {
                    const CGFloat inset = round(rowH * 0.18);
                    const CGFloat divH = rowH - 2.0 * inset;
                    CGContextSetFillColorWithColor(context, divider);
                    if (divH > 0.0) {
                        CGContextFillRect(context,
                                          CGRectMake(floor(centerX),
                                                     height - (rowTop + rowH) + inset,
                                                     1.0, divH));
                    }
                    CGColorRelease(divider);
                }
            }

            for (int side = 0; side < 2; ++side) {
                NSString *coreLabel = side == 0 ? row.leftLabel : row.rightLabel;
                NSString *coreValue = side == 0 ? row.leftValue : row.rightValue;
                const OsdLevel coreLevel = side == 0 ? row.leftLevel : row.rightLevel;
                const int cluster = side == 0 ? row.leftCluster : row.rightCluster;
                const CGFloat halfW = valueCol / 2.0;
                const CGFloat gutter = round(fontPx * 0.16);
                const CGFloat halfLeft = valueLeft + (CGFloat)side * halfW;
                const CGFloat halfRight = halfLeft + halfW;
                const CGFloat textLeft = halfLeft + (side == 0 ? 0.0 : gutter);
                const CGFloat textRight = halfRight - (side == 0 ? gutter : 0.0);
                CGFloat coreLabelWidth = 0.0;
                CGFloat coreLabelAscent;
                CGFloat coreLabelDescent;
                CGFloat coreLabelBaseline;
                CGColorRef coreColor;
                CTLineRef coreLabelLine = NULL;
                CGColorRef coreValueColor;
                CTLineRef coreValueLine = NULL;
                CTFontRef coreValueFont = NULL;
                CGFloat coreValueWidth = 0.0;
                CGFloat maxValueW;

                if (coreLabel == nil) coreLabel = @"--";
                if (coreValue == nil) coreValue = @"--";

                coreColor = CreateClusterColor(cluster);
                if (coreColor != NULL) {
                    coreLabelLine =
                        CreateTextLine(coreLabel, labelFont, coreColor, &coreLabelWidth);
                    CGColorRelease(coreColor);
                }
                coreLabelAscent = CTFontGetAscent(labelFont);
                coreLabelDescent = CTFontGetDescent(labelFont);
                coreLabelBaseline =
                    height - (rowTop + (rowH - (coreLabelAscent + coreLabelDescent)) / 2.0 +
                              coreLabelAscent);
                if (coreLabelLine != NULL) {
                    CGContextSetTextPosition(context, textLeft, coreLabelBaseline);
                    CTLineDraw(coreLabelLine, context);
                    CFRelease(coreLabelLine);
                }

                maxValueW = (textRight - textLeft) - coreLabelWidth - gap;
                if (maxValueW < 4.0) maxValueW = 4.0;
                coreValueColor = CreateLevelColor(coreLevel);
                if (coreValueColor != NULL) {
                    for (CGFloat size = fontPx * 0.90; size >= 5.0; size -= 0.5) {
                        CTFontRef font = CTFontCreateWithName(CFSTR("Menlo-Bold"), size, NULL);
                        if (font == NULL) {
                            font = CTFontCreateWithName(CFSTR("Helvetica-Bold"), size, NULL);
                        }
                        if (font == NULL) break;
                        coreValueLine =
                            CreateTextLine(coreValue, font, coreValueColor, &coreValueWidth);
                        if (coreValueLine != NULL &&
                            (coreValueWidth <= maxValueW || size < 5.5)) {
                            coreValueFont = font;
                            break;
                        }
                        if (coreValueLine != NULL) {
                            CFRelease(coreValueLine);
                            coreValueLine = NULL;
                        }
                        CFRelease(font);
                    }
                }
                if (coreValueLine != NULL && coreValueFont != NULL) {
                    const CGFloat vAscent = CTFontGetAscent(coreValueFont);
                    const CGFloat vDescent = CTFontGetDescent(coreValueFont);
                    const CGFloat valueBaseline =
                        height - (rowTop + (rowH - (vAscent + vDescent)) / 2.0 + vAscent);
                    CGFloat x = textRight - coreValueWidth;
                    if (x < textLeft) x = textLeft;
                    CGContextSetTextPosition(context, x, valueBaseline);
                    CTLineDraw(coreValueLine, context);
                }
                if (coreValueLine != NULL) CFRelease(coreValueLine);
                if (coreValueFont != NULL) CFRelease(coreValueFont);
                if (coreValueColor != NULL) CGColorRelease(coreValueColor);
            }
            continue;
        }
        CGColorRef labelColor = CreateLabelColor(row.label);
        CGColorRef valueColor = CreateLevelColor(row.level);
        CTLineRef labelLine = NULL;
        CTLineRef valueLine = NULL;
        CTFontRef chosenFont = NULL;
        CGFloat labelWidth = 0.0;
        CGFloat valueWidth = 0.0;

        if (labelColor != NULL) {
            labelLine = CreateTextLine(row.label, labelFont, labelColor, &labelWidth);
        }
        /* 数值超宽时逐 0.5px 缩小字号，直至完全落入右侧列宽（不截断、不与标签重叠）。 */
        for (CGFloat size = fontPx; size >= 5.0; size -= 0.5) {
            CTFontRef font = CTFontCreateWithName(CFSTR("Menlo-Bold"), size, NULL);
            if (font == NULL) font = CTFontCreateWithName(CFSTR("Helvetica-Bold"), size, NULL);
            if (font == NULL) break;
            if (valueColor != NULL) {
                valueLine = CreateTextLine(row.value, font, valueColor, &valueWidth);
            }
            if (valueLine != NULL && (valueWidth <= valueCol || size < 5.5)) {
                chosenFont = font;
                break;
            }
            if (valueLine != NULL) {
                CFRelease(valueLine);
                valueLine = NULL;
            }
            CFRelease(font);
        }

        if (labelLine != NULL) {
            const CGFloat ascent = CTFontGetAscent(labelFont);
            const CGFloat descent = CTFontGetDescent(labelFont);
            const CGFloat baseline =
                height - (rowTop + (rowH - (ascent + descent)) / 2.0 + ascent);
            CGContextSetTextPosition(context, padX, baseline);
            CTLineDraw(labelLine, context);
            CFRelease(labelLine);
        }
        if (valueLine != NULL && chosenFont != NULL) {
            const CGFloat ascent = CTFontGetAscent(chosenFont);
            const CGFloat descent = CTFontGetDescent(chosenFont);
            const CGFloat baseline =
                height - (rowTop + (rowH - (ascent + descent)) / 2.0 + ascent);
            CGFloat x = valueRight - valueWidth;
            if (x < valueLeft) x = valueLeft;
            CGContextSetTextPosition(context, x, baseline);
            CTLineDraw(valueLine, context);
        }
        if (valueLine != NULL) CFRelease(valueLine);
        if (chosenFont != NULL) CFRelease(chosenFont);
        if (labelColor != NULL) CGColorRelease(labelColor);
        if (valueColor != NULL) CGColorRelease(valueColor);
        (void)labelWidth;
    }

    image = CGBitmapContextCreateImage(context);

done:
    if (context != NULL) CGContextRelease(context);
    if (space != NULL) CGColorSpaceRelease(space);
    if (labelFont != NULL) CFRelease(labelFont);
    if (valueFont != NULL) CFRelease(valueFont);
    return image;
}

/* ------------------------------------------------------------------ 四方向几何 */

static NSString *CtxKey(const char *symbol, NSString *fallback)
{
    void *ptr = dlsym(RTLD_DEFAULT, symbol);
    if (ptr == NULL) return fallback;
    return *(NSString *const *)ptr;
}

/* 脏检查缓存：只有行文本/颜色等级、视觉 cfg 或有效方向变化时才重画位图与更新 CALayer。 */
@interface OsdRenderCache : NSObject
@property (nonatomic, assign) BOOL valid;
@property (nonatomic, copy) NSString *rowsKey;
@property (nonatomic, assign) int preset;
@property (nonatomic, assign) double scale;
@property (nonatomic, assign) double opacity;
@property (nonatomic, assign) double x;
@property (nonatomic, assign) double y;
@property (nonatomic, assign) BOOL followRotation;
@property (nonatomic, copy) NSString *orientation;
@end

@implementation OsdRenderCache
@end

static void RenderFrame(CALayer *root, const OsdConfig *cfg, const OsdMetrics *metrics,
                        NSString *orientation, CGFloat W, CGFloat H, OsdRenderCache *cache)
{
    NSArray<OsdRow *> *rows;
    NSString *rowsKey;
    NSString *effective;
    OsdPresetMetrics pm;
    const CGFloat unit = 2.0 * (CGFloat)cfg->scale;
    CGFloat bw, bh;
    BOOL portrait;
    CGFloat LW, LH;
    CGFloat nx, ny, lx, ly, lcx, lcy;
    CGFloat px, py, angle;
    CGColorRef background;
    CGColorRef border;
    CGImageRef image;

    rows = BuildRows(cfg, metrics);
    rowsKey = BuildRowsKey(rows);
    effective = cfg->followRotation ? orientation : @"p";
    if (effective == nil) effective = @"p";

    /* 脏检查：行文本+颜色等级、视觉参数、有效方向全部未变化 → 跳过位图分配与 CALayer 更新。 */
    if (cache.valid &&
        cache.preset == cfg->preset &&
        cache.scale == cfg->scale &&
        cache.opacity == cfg->opacity &&
        cache.x == cfg->x &&
        cache.y == cfg->y &&
        cache.followRotation == cfg->followRotation &&
        cache.orientation != nil && [cache.orientation isEqualToString:effective] &&
        cache.rowsKey != nil && [cache.rowsKey isEqualToString:rowsKey]) {
        return;
    }

    PresetMetricsFor(cfg->preset, &pm);
    {
        const CGFloat n = rows.count > 0 ? (CGFloat)rows.count : 1.0;
        const CGFloat heightPt = pm.padYPt * 2.0 + n * pm.rowHeightPt +
                                 (n - 1.0) * pm.rowGapPt;
        bw = round((CGFloat)pm.widthPt * unit);
        bh = round(heightPt * unit);
    }
    portrait = [effective isEqualToString:@"p"] || [effective isEqualToString:@"ud"];
    LW = portrait ? W : H;
    LH = portrait ? H : W;
    if (bw > LW - 56.0) bw = LW - 56.0;
    if (bh > LH - 88.0) bh = LH - 88.0;

    nx = (CGFloat)cfg->x;
    ny = (CGFloat)cfg->y;
    if (nx < 0.0) nx = 0.0;
    if (nx > 1.0) nx = 1.0;
    if (ny < 0.0) ny = 0.0;
    if (ny > 1.0) ny = 1.0;
    {
        const CGFloat marginX = 28.0;
        const CGFloat marginTop = 52.0;
        const CGFloat marginBottom = 36.0;
        CGFloat spanX = LW - 2.0 * marginX - bw;
        CGFloat spanY = LH - marginTop - marginBottom - bh;
        if (spanX < 0.0) spanX = 0.0;
        if (spanY < 0.0) spanY = 0.0;
        lx = marginX + nx * spanX;
        ly = marginTop + ny * spanY;
    }
    lcx = lx + bw / 2.0;
    lcy = ly + bh / 2.0;

    /* 重力向量推导的关系：先逻辑定位，再映射到固定竖屏物理坐标。 */
    if ([effective isEqualToString:@"ud"]) {
        px = W - lcx;
        py = H - lcy;
        angle = M_PI;
    } else if ([effective isEqualToString:@"ll"]) {
        px = W - lcy;
        py = lcx;
        angle = M_PI_2;
    } else if ([effective isEqualToString:@"lr"]) {
        px = lcy;
        py = H - lcx;
        angle = -M_PI_2;
    } else {
        px = lcx;
        py = lcy;
        angle = 0.0;
    }

    background = CGColorCreateGenericRGB(0.02, 0.02, 0.03, (CGFloat)cfg->opacity);
    border = CGColorCreateGenericRGB(0.45, 1.0, 0.62, 0.80);
    image = CreateContentImage(cfg, rows, bw, bh);

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    root.bounds = CGRectMake(0.0, 0.0, bw, bh);
    root.position = CGPointMake(px, py);
    root.affineTransform = CGAffineTransformMakeRotation(angle);
    root.cornerRadius = (CGFloat)pm.cornerPt * unit;
    root.borderWidth = 3.0; /* 1.5 * 2.0 物理像素 */
    root.backgroundColor = background;
    root.borderColor = border;
    root.opaque = NO;
    root.masksToBounds = YES;
    root.contentsGravity = kCAGravityCenter;
    root.contentsScale = 1.0;
    if (image != NULL) {
        root.contents = (__bridge id)image;
        cache.valid = YES;
        cache.rowsKey = rowsKey;
        cache.preset = cfg->preset;
        cache.scale = cfg->scale;
        cache.opacity = cfg->opacity;
        cache.x = cfg->x;
        cache.y = cfg->y;
        cache.followRotation = cfg->followRotation;
        cache.orientation = effective;
    }
    [CATransaction commit];
    if (image != NULL) CGImageRelease(image);
    CGColorRelease(background);
    CGColorRelease(border);
    [CATransaction flush];
}

/* ------------------------------------------------------------------ 主循环 */
static uint64_t NowMs(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void OnSignal(int signo)
{
    (void)signo;
    g_stop = 1;
}

static void InstallSignalHandlers(void)
{
    struct sigaction action;

    memset(&action, 0, sizeof(action));
    action.sa_handler = OnSignal;
    sigemptyset(&action.sa_mask);
    (void)sigaction(SIGTERM, &action, NULL);
    (void)sigaction(SIGINT, &action, NULL);
}

/* 干净退出：撤下 remote context 并 flush 一次，然后 exit(0)。 */
static void ShutdownAndExit(CAContext *ctx) __attribute__((noreturn));
static void ShutdownAndExit(CAContext *ctx)
{
    if (ctx != nil) {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        [ctx invalidate];
        [CATransaction commit];
        [CATransaction flush];
    }
    exit(0);
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    @autoreleasepool {
        InstallSignalHandlers();

        if (access(kEnablePathC, F_OK) != 0) {
            fprintf(stderr, "dagu-osd: %s is absent, exiting\n", kEnablePathC);
            return 0;
        }

        CADisplay *display = [CADisplay mainDisplay];
        if (display == nil) {
            fprintf(stderr, "dagu-osd: no main display\n");
            return 1;
        }
        {
            const unsigned int displayId = [display displayId];
            const CGRect bounds = [display bounds];
            const CGFloat W = bounds.size.width > 0.0 ? bounds.size.width : 1600.0;
            const CGFloat H = bounds.size.height > 0.0 ? bounds.size.height : 2560.0;
            NSString *kDisplayable = CtxKey("kCAContextDisplayable", @"displayable");
            NSString *kIgnoresHit = CtxKey("kCAContextIgnoresHitTest", @"ignoresHitTest");
            NSString *kDisplayId = CtxKey("kCAContextDisplayId", @"displayId");
            NSDictionary *options = @{
                kDisplayable : @YES,
                kIgnoresHit : @YES,
                kDisplayId : @(displayId),
            };
            CAContext *ctx = [CAContext remoteContextWithOptions:options];
            CALayer *root;
            OsdRenderCache *renderCache;
            OsdConfig cfg;
            OsdMetrics metrics;
            struct timespec lastConfigStamp;
            NSString *orientation = @"p";
            BOOL maskRequested = NO;
            uint64_t lastMaskRequestMs = 0;
            BOOL needRender = YES;
            uint64_t lastConfigCheck;
            uint64_t lastFetch = 0;

            if (ctx == nil) {
                fprintf(stderr, "dagu-osd: remoteContextWithOptions returned nil\n");
                return 2;
            }
            ctx.level = 1000000.0f;

            root = [CALayer layer];
            renderCache = [[OsdRenderCache alloc] init];
            root.opaque = NO;
            root.masksToBounds = YES;
            root.contentsGravity = kCAGravityCenter;
            root.contentsScale = 1.0;
            if ([root respondsToSelector:@selector(setAllowsHitTesting:)]) {
                [root setAllowsHitTesting:NO];
            }
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            ctx.layer = root;
            [CATransaction commit];
            [CATransaction flush];

            LoadConfig(&cfg);
            StatConfigStamp(&lastConfigStamp);
            memset(&metrics, 0, sizeof(metrics));
            lastConfigCheck = NowMs();

            fprintf(stderr,
                    "dagu-osd: ready contextId=%u displayId=%u bounds=%.0fx%.0f level=%.0f\n",
                    [ctx contextId], displayId, (double)W, (double)H, ctx.level);

            while (g_stop == 0) {
                @autoreleasepool {
                    const uint64_t now = NowMs();

                    if (access(kEnablePathC, F_OK) != 0) break;

                    if (now - lastConfigCheck >= 200u) {
                        struct timespec stamp;
                        lastConfigCheck = now;
                        StatConfigStamp(&stamp);
                        if (stamp.tv_sec != lastConfigStamp.tv_sec ||
                            stamp.tv_nsec != lastConfigStamp.tv_nsec) {
                            lastConfigStamp = stamp;
                            LoadConfig(&cfg);
                            needRender = YES;
                        }
                        if (access(kEnablePathC, F_OK) != 0) break;
                    }

                    {
                        const uint64_t interval = 1000u / (uint64_t)cfg.refreshHz;
                        if (lastFetch == 0u || now - lastFetch >= interval || needRender) {
                            if (lastFetch == 0u || now - lastFetch >= interval) {
                                NSDictionary *map;
                                lastFetch = now;
                                map = FetchNodeMap();
                                if (map != nil) {
                                    NSString *detected = OrientationFromMap(map);
                                    double probe = 0.0;
                                    BOOL wantMask = NO;
                                    if (detected != nil) {
                                        orientation = detected;
                                    } else if (!maskRequested) {
                                        maskRequested = YES;
                                        wantMask = YES;
                                    }
                                    /* 完整档逐核网格需要 sensor.tsens.cpu0 可读：
                                     * 缺失时也补开 sensor DETAIL，带 5s 冷却防抖。 */
                                    if (cfg.preset == 2 && cfg.showCpu &&
                                        !ValueNumber(map[@"sensor.tsens.cpu0"], &probe)) {
                                        if (lastMaskRequestMs == 0u ||
                                            now - lastMaskRequestMs >= kSensorMaskRetryMs) {
                                            wantMask = YES;
                                        }
                                    }
                                    if (wantMask) {
                                        RequestSensorDetailMask();
                                        lastMaskRequestMs = now;
                                    }
                                }
                                /* map 为 nil 时也采样：MEM 走 Mach 主来源，不依赖 /api/nodes。 */
                                ParseMetrics(map, &metrics);
                                needRender = YES;
                            }
                            if (needRender) {
                                if (access(kEnablePathC, F_OK) != 0) break;
                                RenderFrame(root, &cfg, &metrics, orientation, W, H, renderCache);
                                needRender = NO;
                            }
                        }
                    }
                }
                if (g_stop != 0) break;
                usleep(cfg.refreshHz >= 5 ? 10u * 1000u : 50u * 1000u);
            }
            ShutdownAndExit(ctx);
        }
    }
    return 0;
}
