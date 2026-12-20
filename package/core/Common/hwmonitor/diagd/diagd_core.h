/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu-diagd 的纯 C 内核：HTTP 请求解析、JSON 拼接、TSV/klog 转换、文件名校验。
 *
 * 这一层刻意不带任何 Apple 私有依赖（只用 libc），所以 macOS host 可以直接编译并跑单测
 * （tests/test_diagd_host.c）；dagu_diagd.mm 只负责 socket / sysctl / Foundation 胶水。
 *
 * 全部接口都有界：输入长度显式给出，输出缓冲区显式给出容量，溢出只置 diagd_sb.overflow，
 * 不会越界、不会分配内存。
 */
#ifndef DIAGD_CORE_H
#define DIAGD_CORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DIAGD_MAX_HEADERS 8192u  /* 单次请求头上限（含请求行） */
#define DIAGD_MAX_BODY    2048u  /* POST /api/node|/api/mask 的 body 上限（JSON） */
#define DIAGD_MAX_METHOD  8u
#define DIAGD_MAX_PATH    1024u
#define DIAGD_MAX_QUERY   1024u

#define DIAGD_VERSION  "1.0"
#define DIAGD_PLATFORM "dagu-ipados"

/* 解析出来的请求行。method/path/query 都是 NUL 结尾、已 URL decode 的文本。 */
typedef struct diagd_request {
    char method[DIAGD_MAX_METHOD];
    char path[DIAGD_MAX_PATH];
    char query[DIAGD_MAX_QUERY];
} diagd_request;

/* 有界字符串拼接器：cap 含结尾 NUL；任何一次追加放不下就只置 overflow 并停止写。 */
typedef struct diagd_sb {
    char *buf;
    size_t cap;
    size_t len;      /* 已写长度（不含 NUL） */
    int overflow;    /* 非 0 表示本次拼接被截断 */
} diagd_sb;

/* ------------------------------------------------------------------ 请求解析 */
/* 返回请求头结束（正文起点）的偏移；-1 = 头还没收全。 */
int diagd_headers_end(const char *buf, size_t len);

/* 返回 0 成功；-1 报文不完整/格式错；-2 超过 DIAGD_MAX_HEADERS；-3 非 HTTP/1.x。 */
int diagd_parse_request(const char *buf, size_t len, diagd_request *out);

/* URL decode（`+` -> 空格，`%XX`）。返回写入字节数，失败（非法转义/放不下）-1。 */
int diagd_url_decode(const char *src, size_t len, char *dst, size_t cap);

/* 取 query 中 key 的值（URL decode 后）。1=找到，0=没有，-1=值非法或放不下。 */
int diagd_query_get(const char *query, const char *key, char *dst, size_t cap);

/* ------------------------------------------------------------------ JSON */
void diagd_sb_init(diagd_sb *sb, char *buf, size_t cap);
void diagd_sb_addc(diagd_sb *sb, char c);
void diagd_sb_putmem(diagd_sb *sb, const char *src, size_t len);
void diagd_sb_puts(diagd_sb *sb, const char *src);
void diagd_sb_u64(diagd_sb *sb, uint64_t value);
/* JSON 字符串正文（不含两侧引号）：" \ 与全部 <0x20 控制字符都转义。 */
void diagd_sb_escaped(diagd_sb *sb, const char *src, size_t len);
/* 只在 diagd_is_number() 为真时调用：按 JSON 数字语法落字（前导 0 归一化）。 */
void diagd_sb_number(diagd_sb *sb, const char *src, size_t len);

/* `{"ok":false,"error":"<esc>",<tail>}`；tail 形如 `"nodes":[],"map":{}`。 */
size_t diagd_error_json(const char *message, const char *tail, char *out, size_t cap);

/* `{"ok":false,"errno":<n>,"error":"<esc>"}`：写节点/掩码被内核拒绝时的统一形状。 */
size_t diagd_errno_json(int error_number, const char *message, char *out, size_t cap);

/* `{"ok":true,"path":"…","value":"…"}`：写节点成功的回执。 */
size_t diagd_write_ok_json(const char *path, const char *value, char *out, size_t cap);

/* ------------------------------------------------------------------ 请求头 / JSON body */
/* 在请求头块里找 `name: value`（名字大小写不敏感，值去前导空白）。1=找到，0=没有，-1=放不下。 */
int diagd_header_get(const char *buf, size_t len, const char *name, char *dst, size_t cap);

/* 从 JSON body 里取 key 的字符串值（含 `\\` `\"` `\/` `\b` `\f` `\n` `\r` `\t` `\uXXXX` 反转义）。
 * allow_bare 时也接受裸的 `数字` / `true` / `false` / `null` 记号。
 * 1=取到，0=没有这个 key，-1=语法错/转义错/含控制字符/放不下。 */
int diagd_json_get(const char *json, size_t len, const char *key, int allow_bare, char *dst,
                   size_t cap);
/* 取 key 的非负整数值（只认裸十进制数字；越界或带引号返回 -1）。1=取到，0=没有，-1=错。 */
int diagd_json_get_uint(const char *json, size_t len, const char *key, uint64_t *out);

/* 写节点的字段是否可直接拼进内核的 "<path> <value>"：非空、无空白/控制字符、≤48 字节。 */
int diagd_write_field_ok(const char *text);

/* ------------------------------------------------------------------ 数值 */
/* 纯十进制整数/小数（可带一个前导 `-`）返回 1；`0x10` / `1e9` / `.5` / 空串都返回 0。 */
int diagd_is_number(const char *src, size_t len);
/* 十进制 u64（整串必须被消费）。1=成功。 */
int diagd_parse_u64(const char *src, size_t len, uint64_t *out);

/* ------------------------------------------------------------------ 内核出口转换 */
/* `path\tgroup\tunit\tvalue\n`（值按 HwMonText.h 的 `\\`/`\t`/`\n`/`\r` 转义）
 * -> {"ok":true,"ts":…,"platform":"dagu-ipados","nodes":[…],"map":{…}}。返回写出长度。 */
size_t diagd_nodes_json(const char *tsv, size_t len, uint64_t ts, char *out, size_t cap);

/* `next=<u64> lost=<u64> len=<u64> source=<name>\n` + 正文
 * -> {"ok":true,"source":…,"next":…,"lost":…,"len":…,"text":…}。 */
size_t diagd_log_json(const char *blob, size_t len, char *out, size_t cap);

/* `path\tgroup\tunit\tkind\tperms\tlevel\tenabled\n`（v2.1；老 4 列 path/group/unit/kind 也认）
 * -> {"ok":true,"nodes":[{"path":…,"group":…,"unit":…,"kind":…,"perms":…,"level":n,"enabled":bool}]}。 */
size_t diagd_list_json(const char *tsv, size_t len, char *out, size_t cap);

/* 每行 `group=0x<hex>\n`（内核还会给一行 `*=0x<hex>` 的默认掩码）
 * -> {"ok":true,"masks":{"cpu":1,…}}。 */
size_t diagd_masks_json(const char *text, size_t len, char *out, size_t cap);

/* ------------------------------------------------------------------ /api/ui/config */
/* GET /api/ui/config 的上限：随 boot.img 配套的 dagu.app/2 精选布局 JSON。 */
#define DIAGD_UI_CONFIG_MAX (128u * 1024u)

/* 读取可选的 ui-config.json（有界、只读常规文件、不跟随符号链接）。成功把原始字节写进
 * buf 并置 *out_len，返回 1（调用方原样 200 返回）；文件不存在返回 0（调用方 404）；
 * 过大/不是常规文件/读失败返回 -1。buf 容量至少为 DIAGD_UI_CONFIG_MAX。 */
int diagd_read_ui_config(const char *path, char *buf, size_t cap, size_t *out_len);

/* ------------------------------------------------------------------ 崩溃报告文件名 */
/* 只接受常规文件名：非空、无 `/`、无 `..`、无控制字符、非 `.` 开头，
 * 且以 `.ips` 或 `.ips.synced` 结尾。1=安全。 */
int diagd_safe_ips_name(const char *name);

/* ================================================================ App 安装 / 信任账本 */
/* Plan-2 的纯逻辑层：bundle/stage/cdhash 校验、manifest 相对路径校验、app 名归一化、
 * 以及 /private/var/db/dagu/trusted.tsv 的解析/增删/过滤/JSON 输出。
 * 全部不依赖 Foundation / CommonCrypto，host 单测与设备同一份代码。 */
#define DIAGD_MAX_BUNDLE_ID     128u
#define DIAGD_MAX_APP_NAME      128u
#define DIAGD_MAX_STAGE_REL     512u
#define DIAGD_MAX_APP_PATH      512u
#define DIAGD_MAX_TRUSTED_LINE  1024u
#define DIAGD_MAX_TRUSTED_ENTRIES 128u  /* 与 DaguTrustCache 的 128 条硬上限一致 */
#define DIAGD_MAX_CDHASHES      128u

/* 失败返回值：TSV 函数在参数非法/缓冲区不足时返回它（成功时返回写出字节数，可为 0）。 */
#define DIAGD_LEDGER_ERROR      ((size_t)-1)

/* trusted.tsv 一行：`<bundle_id>\t<cdhash40>\t<category>\t<flags>\t<tc_type>\t<app_path>`。 */
typedef struct diagd_trusted_entry {
    char bundle_id[DIAGD_MAX_BUNDLE_ID + 1u];
    char cdhash[41];
    unsigned category;
    unsigned flags;
    unsigned tc_type;
    char app_path[DIAGD_MAX_APP_PATH];
} diagd_trusted_entry;

/* 仅 `[A-Za-z0-9._-]`，禁 `..`、`/`、空串，长度 <= 128。1=合法。 */
int diagd_valid_bundle_id(const char *text);
/* 必须以 `diag/_stage/` 开头，禁 `..`，字符集 `[A-Za-z0-9._/-]`，长度 <= 512。1=合法。 */
int diagd_valid_stage_rel(const char *text);
/* 恰好 40 位 hex。1=合法。 */
int diagd_valid_cdhash40(const char *text);
/* 恰好 64 位 hex（manifest 的 sha256）。1=合法。 */
int diagd_valid_hex64(const char *text);
/* manifest 内的相对文件路径：非空、非绝对、无 `..` 组件、无控制字符/反斜杠、长度 <= 512。 */
int diagd_valid_bundle_rel(const char *text);
/* 账本 app_path 白名单：/private/var/containers/Bundle/Application/<UUID>/<Name>.app。 */
int diagd_valid_app_path(const char *path);
/* manifest 的 app_name（可带或不带 .app）-> `<stem>.app`；非法或放不下返回 0。 */
int diagd_normalize_app_name(const char *app_name, char *out, size_t cap);
/* 动态 trust cache 只接受 loadable 类型（0x04..0x17）。1=合法。 */
int diagd_valid_tc_type(uint64_t tc_type);

/* 解析单行（可带结尾 `\n` / `\r\n`）。1=合法并填 out，0=格式错/字段非法。 */
int diagd_trusted_parse_line(const char *line, size_t len, diagd_trusted_entry *out);
/* 规范化一行（含结尾 `\n`）。返回长度；条目非法或放不下返回 0。 */
size_t diagd_trusted_format_line(const diagd_trusted_entry *entry, char *out, size_t cap);
/* 删除所有 bundle_id 匹配的行（坏行也一并丢弃）。返回新长度或 DIAGD_LEDGER_ERROR。 */
size_t diagd_trusted_remove(const char *tsv, size_t len, const char *bundle_id,
                            char *out, size_t cap);
/* 追加一行（不查重；保证换行分隔）。返回新长度或 DIAGD_LEDGER_ERROR。 */
size_t diagd_trusted_add(const char *tsv, size_t len, const diagd_trusted_entry *entry,
                         char *out, size_t cap);
/* 只保留 bundle_id 匹配的合法行；bundle_id==NULL 时保留全部合法行。 */
size_t diagd_trusted_filter(const char *tsv, size_t len, const char *bundle_id,
                            char *out, size_t cap);
/* `{"ok":true,"apps":[{"bundle_id":…,"path":…,"cdhashes":[…]}]}`（按 bundle_id 分组）。 */
size_t diagd_trusted_json(const char *tsv, size_t len, char *out, size_t cap);

/* ================================================================ /api/osd */
/* 全局悬浮窗配置：/var/mobile/Media/diag/osd.json 的纯 C 校验/规范化/读写逻辑。
 * 字段全部可选，缺省回落到 App 侧约定的默认值；非法值兜底、越界值夹紧。
 * 所有函数不依赖 Foundation，host 单测与设备同一份代码。 */
#define DIAGD_OSD_CONFIG_MAX (16u * 1024u)   /* osd.json 读取上限 */
#define DIAGD_OSD_PRESET_LEN 16u

typedef struct diagd_osd_config {
    int enabled;              /* 与 osd.enable 标记同步的开关 */
    char preset[DIAGD_OSD_PRESET_LEN];  /* "minimal" | "compact" | "standard" */
    double scale;             /* [0.75, 2.0]，默认 1.25 */
    double opacity;           /* [0.30, 0.95]，默认 0.78 */
    double x;                 /* [0.0, 1.0]，默认 0.03 */
    double y;                 /* [0.0, 1.0]，默认 0.04 */
    int follow_rotation;      /* 默认 1 */
    int refresh_hz;           /* 1 | 2 | 5 | 10 | 20（1s/500ms/200ms/100ms/50ms），默认 1 */
    int show_fps;             /* 默认 1 */
    int show_cpu;             /* 默认 1 */
    int show_gpu;             /* 默认 1 */
    int show_vpu;             /* 默认 1 */
    int show_power;           /* 默认 1 */
    int show_mem;             /* 默认 0 */
} diagd_osd_config;

/* 填入契约默认值：compact / scale 1.25 / opacity 0.78 / x 0.03 / y 0.04 /
 * followRotation true / refreshHz 1 / showFps,Cpu,Gpu,Vpu,Power true / showMem false。 */
void diagd_osd_config_defaults(diagd_osd_config *cfg);

/* 把任意值规范化：非法 preset -> compact，NaN/Inf 回落默认，越界夹紧，
 * refreshHz 吸附到最近档位 1/2/5/10/20（阈值 1.5/3.5/7.5/15.0），布尔字段归一为 0/1。 */
void diagd_osd_config_normalize(diagd_osd_config *cfg);

/* 解析 JSON 对象（字段可选）。0=成功（填充 out 并规范化）；-1=不是 JSON 对象。
 * enabled_present 非 NULL 时写回请求中是否含有合法 enabled 布尔值
 * （调用方据此同步 osd.enable 标记；缺省或非法值不触碰标记）。 */
int diagd_osd_config_parse(const char *json, size_t len, diagd_osd_config *cfg,
                           int *enabled_present);

/* 规范化后的 config 对象 JSON（不含外层 ok/enabled）。
 * 返回写出长度；out/cap 非法或放不下返回 0。 */
size_t diagd_osd_config_json(const diagd_osd_config *cfg, char *out, size_t cap);

/* GET /api/osd 同构响应：
 * {"ok":true,"daemonInstalled":bool,"enabled":bool,"config":{...}}。
 * 返回写出长度；放不下返回 0。 */
size_t diagd_osd_status_json(const diagd_osd_config *cfg, int daemon_installed, int enabled,
                             char *out, size_t cap);

/* 读取 osd.json：1=成功读到并解析；0=不存在或内容不是对象（out 填默认值）；
 * -1=打开/读取失败、不是常规文件或超过 DIAGD_OSD_CONFIG_MAX（out 填默认值）。 */
int diagd_osd_read_config(const char *path, diagd_osd_config *cfg);

/* 原子写 osd.json（先确保父目录存在，临时文件写 fsync 后 rename，0644），
 * 并在 enabled_present 时同步 osd.enable 标记（enabled=true 写 "1\n" 原子创建，
 * enabled=false unlink，ENOENT 视为成功）。0=成功，-1=失败并填 err。 */
int diagd_osd_save(const char *config_path, const char *enable_path,
                   const diagd_osd_config *cfg, int enabled_present, char *err, size_t err_cap);

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif /* DIAGD_CORE_H */
