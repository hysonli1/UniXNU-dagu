/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* diagd_core host 单测：HTTP 解析 / query decode / JSON 转义 / TSV→JSON / klog 头 / .ips 名。
 *
 * 只链 diagd_core.c + libc，macOS host 直接跑（run-host-tests.sh）。
 */
#include "diagd_core.h"

#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_checks;
static int g_failed;

static void check(int condition, const char *what)
{
    ++g_checks;
    if (!condition) {
        ++g_failed;
        fprintf(stderr, "FAIL: %s\n", what);
    }
}

/* 断言 needle 出现在 haystack（子串）。 */
static void check_contains(const char *haystack, const char *needle, const char *what)
{
    ++g_checks;
    if (haystack == NULL || needle == NULL || strstr(haystack, needle) == NULL) {
        ++g_failed;
        fprintf(stderr, "FAIL: %s (want substring %s in %s)\n", what,
                needle != NULL ? needle : "(null)", haystack != NULL ? haystack : "(null)");
    }
}

static void check_absent(const char *haystack, const char *needle, const char *what)
{
    ++g_checks;
    if (haystack != NULL && needle != NULL && strstr(haystack, needle) != NULL) {
        ++g_failed;
        fprintf(stderr, "FAIL: %s (unwanted substring %s in %s)\n", what, needle, haystack);
    }
}

/* ================================================================ 请求解析 */
static void test_headers_end(void)
{
    const char *crlf = "GET /a HTTP/1.1\r\nHost: x\r\n\r\nBODY";
    const char *lf = "GET /a HTTP/1.1\nHost: x\n\nBODY";

    check(diagd_headers_end(crlf, strlen(crlf)) == 28, "headers_end CRLF offset");
    check(diagd_headers_end(lf, strlen(lf)) == 25, "headers_end LF offset");
    check(diagd_headers_end("GET /a HTTP/1.1\r\nHost: x\r\n", 26) == -1, "headers_end incomplete");
    check(diagd_headers_end("", 0) == -1, "headers_end empty");
    check(diagd_headers_end(NULL, 0) == -1, "headers_end NULL");
}

static void test_parse_request(void)
{
    diagd_request req;
    const char *ok = "GET /api/nodes?prefix=vpu.&max=10 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
    const char *opt = "OPTIONS /api/health HTTP/1.1\r\nOrigin: http://x\r\n\r\n";
    const char *post = "POST /api/stop HTTP/1.0\r\n\r\n";
    const char *encoded = "GET /api/logs/crashes/awdd-2024.ips?limit=5%20x HTTP/1.1\r\n\r\n";
    const char *badver = "GET / HTTP/9.9\r\n\r\n";
    const char *bad = "GET\r\n\r\nNOPE";

    check(diagd_parse_request(ok, strlen(ok), &req) == 0, "parse GET ok");
    check(strcmp(req.method, "GET") == 0, "parse method GET");
    check(strcmp(req.path, "/api/nodes") == 0, "parse path");
    check(strcmp(req.query, "prefix=vpu.&max=10") == 0, "parse query");

    check(diagd_parse_request(opt, strlen(opt), &req) == 0, "parse OPTIONS ok");
    check(strcmp(req.method, "OPTIONS") == 0 && req.query[0] == '\0', "parse OPTIONS fields");

    check(diagd_parse_request(post, strlen(post), &req) == 0, "parse POST ok");
    check(strcmp(req.method, "POST") == 0 && strcmp(req.path, "/api/stop") == 0, "parse POST fields");

    check(diagd_parse_request(encoded, strlen(encoded), &req) == 0, "parse encoded ok");
    check(strcmp(req.path, "/api/logs/crashes/awdd-2024.ips") == 0, "parse encoded path");
    check(strcmp(req.query, "limit=5 x") == 0, "parse encoded query decodes %20");

    check(diagd_parse_request(badver, strlen(badver), &req) == -3, "parse rejects HTTP/9.9");
    check(diagd_parse_request(bad, strlen(bad), &req) == -1, "parse rejects malformed line");
    check(diagd_parse_request("GET /a HTTP/1.1\r\n", 17, &req) == -1, "parse incomplete headers");

    /* 8 KiB 头上限：超限拒绝，不越界读。 */
    {
        static char big[DIAGD_MAX_HEADERS + 64];
        memset(big, 'A', sizeof(big));
        memcpy(big, "GET / HTTP/1.1\r\n", 17);
        big[sizeof(big) - 4] = '\r';
        big[sizeof(big) - 3] = '\n';
        big[sizeof(big) - 2] = '\r';
        big[sizeof(big) - 1] = '\n';
        check(diagd_parse_request(big, sizeof(big), &req) == -2, "parse rejects >8 KiB headers");
        check(diagd_parse_request(big, DIAGD_MAX_HEADERS, &req) == -1,
              "parse keeps waiting below the cap");
    }
}

static void test_url_and_query(void)
{
    char out[64];
    diagd_request req;

    check(diagd_url_decode("vpu%2E0%2Eclock", strlen("vpu%2E0%2Eclock"), out,
                           sizeof(out)) == 11, "url_decode length");
    check(strcmp(out, "vpu.0.clock") == 0, "url_decode bytes");
    check(diagd_url_decode("a+b", 3, out, sizeof(out)) == 3 && strcmp(out, "a b") == 0,
          "url_decode plus");
    check(diagd_url_decode("%zz", 3, out, sizeof(out)) == -1, "url_decode bad hex");
    check(diagd_url_decode("%4", 2, out, sizeof(out)) == -1, "url_decode truncated escape");
    check(diagd_url_decode("%00", 3, out, sizeof(out)) == -1, "url_decode NUL rejected");
    check(diagd_url_decode("abcdef", 6, out, 4) == -1, "url_decode cap too small");

    check(diagd_query_get("a=1&b=2", "b", out, sizeof(out)) == 1 && strcmp(out, "2") == 0,
          "query_get second key");
    check(diagd_query_get("a=1&b=2", "c", out, sizeof(out)) == 0, "query_get missing key");
    check(diagd_query_get("ab=1", "a", out, sizeof(out)) == 0, "query_get no prefix match");
    check(diagd_query_get("flag", "flag", out, sizeof(out)) == 1 && out[0] == '\0',
          "query_get bare key");
    check(diagd_query_get("prefix=", "prefix", out, sizeof(out)) == 1 && out[0] == '\0',
          "query_get empty value");
    check(diagd_query_get("prefix=vpu%2E", "prefix", out, sizeof(out)) == 1 &&
          strcmp(out, "vpu.") == 0, "query_get decodes value");
    check(diagd_query_get("a=%zz", "a", out, sizeof(out)) == -1, "query_get bad escape");
    check(diagd_query_get(NULL, "a", out, sizeof(out)) == 0, "query_get NULL query");

    /* parse_request 不把 query 里的 '+' 当空格以外的语义，也不吃掉 path。 */
    check(diagd_parse_request("GET /a?x=1+2 HTTP/1.1\r\n\r\n", 25, &req) == 0 &&
          strcmp(req.query, "x=1 2") == 0, "parse plus in query");
}

/* ================================================================ JSON */
static void test_json_escape(void)
{
    char buf[256];
    diagd_sb sb;

    diagd_sb_init(&sb, buf, sizeof(buf));
    diagd_sb_escaped(&sb, "a\"b\\c", 5);
    check(strcmp(buf, "a\\\"b\\\\c") == 0, "escape quote+backslash");

    diagd_sb_init(&sb, buf, sizeof(buf));
    diagd_sb_escaped(&sb, "l1\nl2\r\tend", 10);
    check(strcmp(buf, "l1\\nl2\\r\\tend") == 0, "escape newline/CR/TAB");

    diagd_sb_init(&sb, buf, sizeof(buf));
    diagd_sb_escaped(&sb, "\x01\x1f", 2);
    check(strcmp(buf, "\\u0001\\u001f") == 0, "escape control chars as \\u00xx");

    diagd_sb_init(&sb, buf, sizeof(buf));
    diagd_sb_escaped(&sb, "caf\xc3\xa9", 5); /* UTF-8 原样透传 */
    check(strcmp(buf, "caf\xc3\xa9") == 0, "escape keeps UTF-8 bytes");

    diagd_sb_init(&sb, buf, 4);
    diagd_sb_puts(&sb, "abcdef");
    check(sb.overflow == 1 && strlen(buf) == 3, "sb truncates at cap and flags overflow");

    diagd_sb_init(&sb, buf, sizeof(buf));
    diagd_sb_u64(&sb, 0);
    diagd_sb_addc(&sb, '/');
    diagd_sb_u64(&sb, 18446744073709551615ULL);
    check(strcmp(buf, "0/18446744073709551615") == 0, "sb u64 prints full range");

    diagd_sb_init(&sb, buf, sizeof(buf));
    diagd_sb_number(&sb, "007", 3);
    diagd_sb_addc(&sb, ',');
    diagd_sb_number(&sb, "-0.50", 5);
    check(strcmp(buf, "7,-0.50") == 0, "sb number normalises leading zeros");
}

static void test_numbers(void)
{
    check(diagd_is_number("1517", 4) == 1, "number int");
    check(diagd_is_number("-12", 3) == 1, "number negative");
    check(diagd_is_number("0", 1) == 1, "number zero");
    check(diagd_is_number("3.50", 4) == 1, "number decimal");
    check(diagd_is_number("-0.5", 4) == 1, "number negative decimal");
    check(diagd_is_number("", 0) == 0, "number empty");
    check(diagd_is_number("-", 1) == 0, "number sign only");
    check(diagd_is_number("1.", 2) == 0, "number trailing dot");
    check(diagd_is_number(".5", 2) == 0, "number leading dot");
    check(diagd_is_number("1e9", 3) == 0, "number exponent rejected");
    check(diagd_is_number("0x10", 4) == 0, "number hex rejected");
    check(diagd_is_number("1.2.3", 5) == 0, "number two dots rejected");
    check(diagd_is_number(" 1", 2) == 0, "number leading space rejected");
    check(diagd_is_number("1 ", 2) == 0, "number trailing space rejected");
    check(diagd_is_number("nan", 3) == 0, "number nan rejected");

    {
        uint64_t v = 0;
        check(diagd_parse_u64("18446744073709551615", 20, &v) == 1 &&
              v == 18446744073709551615ULL, "parse_u64 max");
        check(diagd_parse_u64("18446744073709551616", 20, &v) == 0, "parse_u64 overflow");
        check(diagd_parse_u64("12a", 3, &v) == 0, "parse_u64 bad digit");
    }
}

/* ================================================================ TSV → JSON */
static void test_nodes_json(void)
{
    static char out[16384];
    const char *tsv =
        "cpu.0.mhz\tcpu\tMHz\t1517\n"
        "cpu.0.load\tcpu\tpct\t3.50\n"
        "gpu.name\tgpu\t\tAdreno 650\t7xx\n"
        "gpu.escaped\tgpu\t\twith\\tTAB and\\nLF and\\\\slash and\\rCR\n"
        "bad.path\tgpu\tunit\t1\n"
        "\n"
        "weird\tgpu\tu\t007\n"
        "broken_row_no_tabs\n"
        "last.one\tmem\tB\t-12";

    const size_t n = diagd_nodes_json(tsv, strlen(tsv), 1797301947u, out, sizeof(out));
    check(n == strlen(out), "nodes_json returns the length");
    check_contains(out, "{\"ok\":true,\"ts\":1797301947", "nodes_json header");
    check_contains(out, "\"platform\":\"dagu-ipados\"", "nodes_json platform");
    check_contains(out,
                   "{\"path\":\"cpu.0.mhz\",\"group\":\"cpu\",\"unit\":\"MHz\","
                   "\"value\":\"1517\",\"num\":1517}",
                   "nodes_json numeric node");
    check_contains(out, "\"map\":{\"cpu.0.mhz\":1517", "nodes_json map numeric");
    check_contains(out, "\"cpu.0.load\":3.50", "nodes_json decimal map");
    /* 含 TAB 的 value 在 TSV 里是第 5 个字段之后的部分：多出来的字段被丢弃，
     * 但 value 本身必须原样转成字符串（不是数字），并进 map。 */
    check_contains(out, "\"value\":\"Adreno 650\"", "nodes_json value keeps spaces");
    check_absent(out, "\"num\":null", "nodes_json has no null num");
    check_contains(out,
                   "\"value\":\"with\\tTAB and\\nLF and\\\\slash and\\rCR\"",
                   "nodes_json unescapes TSV then re-escapes JSON");
    check_contains(out,
                   "\"map\":{\"cpu.0.mhz\":1517,\"cpu.0.load\":3.50", "nodes_json map order");
    check_contains(out, "\"gpu.name\":\"Adreno 650\"", "nodes_json map string value");
    check_contains(out, "\"path\":\"weird\"", "nodes_json keeps bad-ish rows");
    check_contains(out, "\"weird\":7", "nodes_json normalises leading zeros");
    check_contains(out, "\"path\":\"last.one\"", "nodes_json last row without newline");
    check_contains(out, "\"last.one\":-12", "nodes_json negative value in map");
    check(strcmp(out + strlen(out) - 2, "}}") == 0, "nodes_json closes object");
    check_absent(out, "\"num\":\"", "nodes_json num is never quoted");
    check_contains(out, "\"value\":\"\"", "nodes_json missing value is an empty string");

    /* 空输入 / NULL / 小缓冲：不崩、不越界，且总能用 length 定位结尾。 */
    check(diagd_nodes_json("", 0, 1u, out, sizeof(out)) > 0, "nodes_json empty input");
    check_contains(out, "\"nodes\":[],\"map\":{}", "nodes_json empty arrays");
    check(diagd_nodes_json(NULL, 0, 1u, out, sizeof(out)) > 0, "nodes_json NULL input");
    {
        char tiny[64];
        const size_t used = diagd_nodes_json(tsv, strlen(tsv), 7u, tiny, sizeof(tiny));
        check(used == sizeof(tiny) - 1, "nodes_json reports a full small buffer");
        check(strlen(tiny) == sizeof(tiny) - 1, "nodes_json NUL-terminates a small buffer");
    }
}

/* ================================================================ klog 头 */
static void test_log_json(void)
{
    static char out[65536];
    const char *ok = "next=4242 lost=7 len=11 source=klog\nhello\nworld";
    const char *empty = "next=0 lost=0 len=0 source=klog\n";
    const char *noeol = "next=1 lost=2 len=3 source=syslog";
    const char *bad = "next=1 lost=2 source=klog\nbody";
    const char *badnum = "next=abc lost=2 len=3 source=klog\n";

    check(diagd_log_json(ok, strlen(ok), out, sizeof(out)) == strlen(out), "log_json length");
    check_contains(out, "{\"ok\":true,\"source\":\"klog\"", "log_json ok/source");
    check_contains(out, "\"next\":4242,\"lost\":7,\"len\":11", "log_json counters");
    check_contains(out, "\"text\":\"hello\\nworld\"", "log_json body escaped");

    check(diagd_log_json(empty, strlen(empty), out, sizeof(out)) > 0, "log_json empty body");
    check_contains(out, "\"text\":\"\"", "log_json empty body text");

    check(diagd_log_json(noeol, strlen(noeol), out, sizeof(out)) > 0, "log_json header without body");
    check_contains(out, "\"source\":\"syslog\"", "log_json source without newline");
    check_contains(out, "\"text\":\"\"", "log_json missing body is empty");

    check(diagd_log_json(bad, strlen(bad), out, sizeof(out)) > 0, "log_json malformed returns json");
    check_contains(out, "\"ok\":false", "log_json malformed is ok:false");
    check(diagd_log_json(badnum, strlen(badnum), out, sizeof(out)) > 0, "log_json bad u64 returns json");
    check_contains(out, "\"ok\":false", "log_json bad u64 is ok:false");
    check(diagd_log_json("", 0, out, sizeof(out)) > 0, "log_json empty input");
    check(diagd_log_json(NULL, 0, out, sizeof(out)) > 0, "log_json NULL input");

    /* 正文里的引号/控制字符都转义，正文本身不被截断（长度以实际字节为准）。 */
    {
        const char *nasty = "next=1 lost=0 len=4 source=klog\n\"\x01\\";
        check(diagd_log_json(nasty, strlen(nasty), out, sizeof(out)) > 0, "log_json nasty body");
        check_contains(out, "\"text\":\"\\\"\\u0001\\\\\"", "log_json nasty body escaped");
    }
}

/* ================================================================ .ips 名 */
static void test_ips_names(void)
{
    char longname[220];

    check(diagd_safe_ips_name("awdd-2024-01-02-030405.ips") == 1, "ips plain name");
    check(diagd_safe_ips_name("panic-full-2024.ips.synced") == 1, "ips synced name");
    check(diagd_safe_ips_name("SpringBoard 2024-01-02.ips") == 1, "ips name with spaces");
    check(diagd_safe_ips_name("") == 0, "ips empty rejected");
    check(diagd_safe_ips_name(NULL) == 0, "ips NULL rejected");
    check(diagd_safe_ips_name("..") == 0, "ips dotdot rejected");
    check(diagd_safe_ips_name("../etc/passwd.ips") == 0, "ips traversal rejected");
    check(diagd_safe_ips_name("a/../b.ips") == 0, "ips inner traversal rejected");
    check(diagd_safe_ips_name("sub/dir/x.ips") == 0, "ips slash rejected");
    check(diagd_safe_ips_name("sub\\x.ips") == 0, "ips backslash rejected");
    check(diagd_safe_ips_name("/etc/x.ips") == 0, "ips absolute rejected");
    check(diagd_safe_ips_name(".hidden.ips") == 0, "ips dotfile rejected");
    check(diagd_safe_ips_name("x.txt") == 0, "ips wrong suffix rejected");
    check(diagd_safe_ips_name("x.ips.lock") == 0, "ips wrong extra suffix rejected");
    check(diagd_safe_ips_name("ips") == 0, "ips bare suffix rejected");
    check(diagd_safe_ips_name(".ips") == 0, "ips dot-only stem rejected");
    check(diagd_safe_ips_name("a:b.ips") == 0, "ips colon rejected");
    check(diagd_safe_ips_name("a\nb.ips") == 0, "ips control char rejected");
    memset(longname, 'a', sizeof(longname) - 5);
    memcpy(longname + sizeof(longname) - 5, ".ips", 4);
    longname[sizeof(longname) - 1] = '\0';
    check(strlen(longname) == sizeof(longname) - 1, "ips long name built");
    check(diagd_safe_ips_name(longname) == 0, "ips over-long name rejected");
}

/* ================================================================ error json */
static void test_error_json(void)
{
    static char out[512];

    check(diagd_error_json("boom \"x\"", "\"nodes\":[],\"map\":{}", out, sizeof(out)) > 0,
          "error_json length");
    check_contains(out, "{\"ok\":false,\"error\":\"boom \\\"x\\\"\",\"nodes\":[],\"map\":{}}",
                   "error_json full shape");
    check(diagd_error_json(NULL, NULL, out, sizeof(out)) > 0, "error_json NULL args");
    check_contains(out, "{\"ok\":false,\"error\":\"\"}", "error_json NULL tail");
}

/* ================================================================ v2.1 /api/list */
static void test_list_json(void)
{
    static char out[16384];
    const char *tsv =
        "disp.bl.level\tdisp\t\tpull\trw\t1\t1\n"
        "cpu.0.mhz\tcpu\tMHz\tu64\tr\t2\t0\n"
        "gpu.esc\tgpu\tx\tstr\trw\t4\t1\n"
        "cpu.0.mhz\tcpu\tMHz\tu64\n";          /* 老 4 列 */

    check(diagd_list_json(tsv, strlen(tsv), out, sizeof(out)) == strlen(out), "list_json length");
    check_contains(out,
                   "{\"path\":\"disp.bl.level\",\"group\":\"disp\",\"unit\":\"\",\"kind\":\"pull\","
                   "\"perms\":\"rw\",\"level\":1,\"enabled\":true}",
                   "list_json 7 columns");
    check_contains(out,
                   "{\"path\":\"cpu.0.mhz\",\"group\":\"cpu\",\"unit\":\"MHz\",\"kind\":\"u64\","
                   "\"perms\":\"r\",\"level\":2,\"enabled\":false}",
                   "list_json masked node keeps enabled:false");
    check_contains(out, "\"level\":4,\"enabled\":true", "list_json level 4");
    /* 老 4 列：perms 空、level 0、enabled 默认 true。 */
    check_contains(out,
                   "{\"path\":\"cpu.0.mhz\",\"group\":\"cpu\",\"unit\":\"MHz\",\"kind\":\"u64\","
                   "\"perms\":\"\",\"level\":0,\"enabled\":true}",
                   "list_json 4 column compatibility");
    check(diagd_list_json("", 0, out, sizeof(out)) > 0, "list_json empty");
    check_contains(out, "{\"ok\":true,\"nodes\":[]}", "list_json empty array");
    check(diagd_list_json(NULL, 0, out, sizeof(out)) > 0, "list_json NULL");
    check_contains(out, "\"nodes\":[]", "list_json NULL array");

    /* TSV 转义 / 坏行 / 未知 enabled 文本。 */
    {
        const char *odd = "a\\tb\tg\tu\tpull\trw\t9\tyes\n"
                          "\n"
                          "no_tabs\n"
                          "x.2\tg\tu\tpull\trw\tbad\t0\n";
        check(diagd_list_json(odd, strlen(odd), out, sizeof(out)) > 0, "list_json odd rows");
        check_contains(out, "\"path\":\"a\\tb\"", "list_json unescapes TSV path");
        check_contains(out, "\"level\":0,\"enabled\":true", "list_json bad level -> 0, yes -> true");
        check_contains(out, "\"path\":\"x.2\"", "list_json keeps later rows");
        check_contains(out, "\"enabled\":false", "list_json enabled 0");
    }
}

/* ================================================================ DaguDiag v2 /api/ui/config */
static void test_ui_config(void)
{
    char path[] = "/tmp/dagu-ui-config-host.XXXXXX";
    char bigpath[] = "/tmp/dagu-ui-config-big.XXXXXX";
    char buf[512];
    static char big[DIAGD_UI_CONFIG_MAX + 1];
    const char *body = "{\"schema\":\"dagu.app/2\",\"pages\":[{\"id\":\"home\"}]}\n";
    size_t len = 123u;
    int fd;
    int bfd;
    diagd_request req;
    const char *route = "GET /api/ui/config HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";

    /* The request parser keeps the path intact (the daemon's route table matches it). */
    check(diagd_parse_request(route, strlen(route), &req) == 0, "ui config request parses");
    check(strcmp(req.method, "GET") == 0, "ui config request method GET");
    check(strcmp(req.path, "/api/ui/config") == 0, "ui config request path");
    check(strcmp(req.query, "") == 0, "ui config request has no query");

    /* Existing file: bytes come back verbatim with their exact length. */
    fd = mkstemp(path);
    check(fd >= 0, "ui config mkstemp");
    if (fd >= 0) {
        check(write(fd, body, strlen(body)) == (ssize_t)strlen(body), "ui config write");
        check(close(fd) == 0, "ui config close");
        check(diagd_read_ui_config(path, buf, sizeof(buf), &len) == 1, "ui config read 1");
        check(len == strlen(body), "ui config length");
        check(memcmp(buf, body, len) == 0, "ui config bytes verbatim");
        /* A caller buffer smaller than the file is refused, not truncated. */
        len = 999u;
        check(diagd_read_ui_config(path, buf, 8u, &len) == -1, "ui config small cap refused");
        check(len == 0u, "ui config small cap clears length");
        /* Missing file: 0 (the daemon answers 404). */
        check(unlink(path) == 0, "ui config unlink");
        len = 123u;
        check(diagd_read_ui_config(path, buf, sizeof(buf), &len) == 0, "ui config missing -> 0");
        check(len == 0u, "ui config missing clears length");
    }

    /* Exactly the limit is accepted; one byte more is refused. */
    bfd = mkstemp(bigpath);
    check(bfd >= 0, "ui config big mkstemp");
    if (bfd >= 0) {
        memset(big, 'x', sizeof(big));
        {
            const size_t atLimit = DIAGD_UI_CONFIG_MAX;
            size_t sent = 0u;
            int ok = 1;
            while (sent < atLimit) {
                const ssize_t n = write(bfd, big + sent, atLimit - sent);
                if (n <= 0) { ok = 0; break; }
                sent += (size_t)n;
            }
            check(ok, "ui config limit write");
        }
        check(close(bfd) == 0, "ui config big close");
        len = 0u;
        check(diagd_read_ui_config(bigpath, big, sizeof(big), &len) == 1, "ui config 128 KiB ok");
        check(len == DIAGD_UI_CONFIG_MAX, "ui config 128 KiB length");

        bfd = open(bigpath, O_WRONLY | O_TRUNC);
        check(bfd >= 0, "ui config big reopen");
        if (bfd >= 0) {
            check(write(bfd, big, sizeof(big)) == (ssize_t)sizeof(big), "ui config over-limit write");
            check(close(bfd) == 0, "ui config over-limit close");
            len = 999u;
            check(diagd_read_ui_config(bigpath, big, sizeof(big), &len) == -1,
                  "ui config 128 KiB + 1 refused");
            check(len == 0u, "ui config over-limit clears length");
        }
        check(unlink(bigpath) == 0, "ui config big unlink");
    }

    /* Directories and NULL arguments are refused. */
    len = 999u;
    check(diagd_read_ui_config("/", buf, sizeof(buf), &len) == -1, "ui config directory refused");
    check(diagd_read_ui_config(NULL, buf, sizeof(buf), &len) == -1, "ui config NULL path");
    check(diagd_read_ui_config(path, NULL, sizeof(buf), &len) == -1, "ui config NULL buf");
    check(diagd_read_ui_config(path, buf, sizeof(buf), NULL) == -1, "ui config NULL out_len");
}

/* ================================================================ v2.1 /api/mask */
static void test_masks_json(void)
{
    static char out[4096];
    const char *text = "cpu=0x1\r\ngpu=0x2\n\nvpu=3\n*=0xF\nnope\n=0x1\nbad=0xZZ\n";

    check(diagd_masks_json(text, strlen(text), out, sizeof(out)) == strlen(out), "masks_json length");
    check_contains(out, "{\"ok\":true,\"masks\":{", "masks_json header");
    check_contains(out, "\"cpu\":1", "masks_json cpu");
    check_contains(out, "\"gpu\":2", "masks_json gpu");
    check_contains(out, "\"vpu\":3", "masks_json decimal value");
    check_contains(out, "\"*\":15", "masks_json default line");
    check_absent(out, "nope", "masks_json drops the malformed line");
    check_absent(out, "bad", "masks_json drops a bad hex value");
    check(diagd_masks_json("", 0, out, sizeof(out)) > 0, "masks_json empty");
    check_contains(out, "{\"ok\":true,\"masks\":{}}", "masks_json empty object");
    check(diagd_masks_json("cpu=0x100\n", 11, out, sizeof(out)) > 0, "masks_json wide value");
    check_contains(out, "\"cpu\":256", "masks_json reads beyond 8 bits");
}

/* ================================================================ v2.1 JSON body */
static void test_json_body(void)
{
    char out[128];
    uint64_t number = 0;
    const char *write_body = "{\"path\":\"disp.bl.level\",\"value\":\"1024\"}";
    const char *bare = "{\"path\":\"disp.bl.level\",\"value\":1024}";
    const char *escapes = "{\"path\":\"a\\\"b\\\\c\\/d\",\"value\":\"\\u0041\\u4e2d\"}";
    const char *masked = "{\"group\":\"vpu\",\"mask\":3}";

    check(diagd_json_get(write_body, strlen(write_body), "path", 0, out, sizeof(out)) == 1 &&
          strcmp(out, "disp.bl.level") == 0, "json_get path");
    check(diagd_json_get(write_body, strlen(write_body), "value", 0, out, sizeof(out)) == 1 &&
          strcmp(out, "1024") == 0, "json_get value string");
    check(diagd_json_get(bare, strlen(bare), "value", 1, out, sizeof(out)) == 1 &&
          strcmp(out, "1024") == 0, "json_get bare number");
    check(diagd_json_get(bare, strlen(bare), "value", 0, out, sizeof(out)) == -1,
          "json_get bare number refused when not allowed");
    check(diagd_json_get(escapes, strlen(escapes), "path", 0, out, sizeof(out)) == 1 &&
          strcmp(out, "a\"b\\c/d") == 0, "json_get unescapes path");
    check(diagd_json_get(escapes, strlen(escapes), "value", 0, out, sizeof(out)) == 1 &&
          strcmp(out, "A\xe4\xb8\xad") == 0, "json_get decodes a \\uXXXX escape to UTF-8");
    check(diagd_json_get(masked, strlen(masked), "group", 0, out, sizeof(out)) == 1 &&
          strcmp(out, "vpu") == 0, "json_get group");
    check(diagd_json_get(masked, strlen(masked), "missing", 0, out, sizeof(out)) == 0,
          "json_get missing key");
    check(diagd_json_get("{\"note\":\"path\",\"value\":\"x\"}", 31, "path", 0, out,
                         sizeof(out)) == 0, "json_get does not match a key inside a value");
    check(diagd_json_get("{\"path\":\"x}", 12, "path", 0, out, sizeof(out)) == -1,
          "json_get unterminated string");
    check(diagd_json_get("{\"path\":\"a\nb\"}", 15, "path", 0, out, sizeof(out)) == -1,
          "json_get rejects a raw control character");
    check(diagd_json_get("{\"path\":\"a\\u0000b\"}", 20, "path", 0, out, sizeof(out)) == -1,
          "json_get rejects \\u0000");
    check(diagd_json_get("{\"path\":\"a\\u12\"}", 17, "path", 0, out, sizeof(out)) == -1,
          "json_get rejects a short \\u escape");
    check(diagd_json_get("{\"path\":\"a\\qb\"}", 16, "path", 0, out, sizeof(out)) == -1,
          "json_get rejects an unknown escape");
    check(diagd_json_get("{\"path\":\"abcdef\"}", 18, "path", 0, out, 4) == -1,
          "json_get refuses a too-small buffer");

    check(diagd_json_get_uint(masked, strlen(masked), "mask", &number) == 1 && number == 3,
          "json_get_uint mask");
    check(diagd_json_get_uint("{\"mask\":\"3\"}", 12, "mask", &number) == -1,
          "json_get_uint refuses a quoted number");
    check(diagd_json_get_uint("{\"mask\":-1}", 11, "mask", &number) == -1,
          "json_get_uint refuses a negative");
    check(diagd_json_get_uint("{\"mask\":256}", 12, "mask", &number) == 1 && number == 256,
          "json_get_uint leaves the 0..255 range to the daemon");
    check(diagd_json_get_uint(masked, strlen(masked), "nope", &number) == 0,
          "json_get_uint missing key");

    /* 写节点的字段白名单：空白/控制字符/超长都拒绝（它们会破坏 "<path> <value>"）。 */
    check(diagd_write_field_ok("disp.bl.level") == 1, "write_field normal");
    check(diagd_write_field_ok("1024") == 1, "write_field number");
    check(diagd_write_field_ok("\xe6\xb8\xa9\xe5\xba\xa6") == 1, "write_field UTF-8");
    check(diagd_write_field_ok("") == 0, "write_field empty");
    check(diagd_write_field_ok("a b") == 0, "write_field space");
    check(diagd_write_field_ok("a\tb") == 0, "write_field tab");
    check(diagd_write_field_ok("a\nb") == 0, "write_field newline");
    check(diagd_write_field_ok("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa") == 0,
          "write_field 49 bytes");
    check(diagd_write_field_ok("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa") == 1,
          "write_field 48 bytes");

    check(diagd_write_ok_json("a.b", "1", out, sizeof(out)) > 0, "write_ok length");
    check(strcmp(out, "{\"ok\":true,\"path\":\"a.b\",\"value\":\"1\"}") == 0, "write_ok shape");
    check(diagd_errno_json(13, "sysctl kern.hw_mon_write: Permission denied", out,
                           sizeof(out)) > 0, "errno_json length");
    check(strcmp(out, "{\"ok\":false,\"errno\":13,\"error\":\"sysctl kern.hw_mon_write: "
                      "Permission denied\"}") == 0, "errno_json shape");
}

/* ================================================================ Content-Length */
static void test_header_get(void)
{
    char out[32];
    const char *post = "POST /api/node HTTP/1.1\r\nHost: x\r\nContent-Length: 42\r\n\r\n{}";
    const char *lower = "POST /api/node HTTP/1.1\r\ncontent-length:  7 \r\n\r\n{}";
    const char *get = "GET /api/health HTTP/1.1\r\nHost: x\r\n\r\n";

    check(diagd_header_get(post, strlen(post), "Content-Length", out, sizeof(out)) == 1 &&
          strcmp(out, "42") == 0, "header_get Content-Length");
    check(diagd_header_get(lower, strlen(lower), "content-length", out, sizeof(out)) == 1 &&
          strcmp(out, "7") == 0, "header_get is case-insensitive and trims");
    check(diagd_header_get(get, strlen(get), "Content-Length", out, sizeof(out)) == 0,
          "header_get missing header");
    check(diagd_header_get(get, strlen(get), "Host", out, sizeof(out)) == 1 &&
          strcmp(out, "x") == 0, "header_get Host");
    check(diagd_header_get("POST / HTTP/1.1\r\n", 19, "Host", out, sizeof(out)) == -1,
          "header_get incomplete headers");
    check(diagd_header_get(post, strlen(post), "Content-Length", out, 2) == -1,
          "header_get too-small buffer");
}

/* ================================================================ Plan-2 App 安装 / 信任账本 */
static const char *const kHashA = "0123456789abcdef0123456789abcdef01234567";
static const char *const kHashB = "fedcba9876543210fedcba9876543210fedcba98";
static const char *const kHashC = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
static const char *const kAppPathA =
    "/private/var/containers/Bundle/Application/"
    "11111111-1111-1111-1111-111111111111/DaguDiag.app";
static const char *const kAppPathB =
    "/private/var/containers/Bundle/Application/"
    "22222222-2222-2222-2222-222222222222/Other.app";

static void make_trusted_line(char *buf, size_t cap, const char *id, const char *hash,
                              const char *cat, const char *flags, const char *tc,
                              const char *path)
{
    snprintf(buf, cap, "%s\t%s\t%s\t%s\t%s\t%s\n", id, hash, cat, flags, tc, path);
}

static void test_app_identifiers(void)
{
    char big[600];
    char name[DIAGD_MAX_APP_NAME + 8];

    check(diagd_valid_bundle_id("com.dagu.diag") == 1, "bundle_id normal");
    check(diagd_valid_bundle_id("A_b-c.d") == 1, "bundle_id charset");
    check(diagd_valid_bundle_id("a") == 1, "bundle_id one char");
    check(diagd_valid_bundle_id(NULL) == 0, "bundle_id NULL");
    check(diagd_valid_bundle_id("") == 0, "bundle_id empty");
    check(diagd_valid_bundle_id("a/b") == 0, "bundle_id slash");
    check(diagd_valid_bundle_id("..") == 0, "bundle_id dots");
    check(diagd_valid_bundle_id("a..b") == 0, "bundle_id embedded dots");
    check(diagd_valid_bundle_id("a b") == 0, "bundle_id space");
    check(diagd_valid_bundle_id("a\tb") == 0, "bundle_id tab");
    check(diagd_valid_bundle_id("a:b") == 0, "bundle_id colon");
    check(diagd_valid_bundle_id("a\\b") == 0, "bundle_id backslash");
    check(diagd_valid_bundle_id("a\xc3\xbc") == 0, "bundle_id non-ascii");
    memset(big, 'a', 128);
    big[128] = '\0';
    check(diagd_valid_bundle_id(big) == 1, "bundle_id 128 chars");
    memset(big, 'a', 129);
    big[129] = '\0';
    check(diagd_valid_bundle_id(big) == 0, "bundle_id 129 chars");

    check(diagd_valid_stage_rel("diag/_stage/com.dagu.diag") == 1, "stage normal");
    check(diagd_valid_stage_rel("diag/_stage/a/b-c_d.e") == 1, "stage nested");
    check(diagd_valid_stage_rel(NULL) == 0, "stage NULL");
    check(diagd_valid_stage_rel("") == 0, "stage empty");
    check(diagd_valid_stage_rel("diag/_stage/") == 0, "stage bare prefix");
    check(diagd_valid_stage_rel("diag/_stage") == 0, "stage prefix without slash");
    check(diagd_valid_stage_rel("/diag/_stage/x") == 0, "stage absolute");
    check(diagd_valid_stage_rel("diag/stage/x") == 0, "stage wrong prefix");
    check(diagd_valid_stage_rel("diag/_stage/..") == 0, "stage dotdot");
    check(diagd_valid_stage_rel("diag/_stage/a/../b") == 0, "stage traversal");
    check(diagd_valid_stage_rel("diag/_stage/a b") == 0, "stage space");
    check(diagd_valid_stage_rel("diag/_stage/a\\b") == 0, "stage backslash");
    check(diagd_valid_stage_rel("diag/_stage//x") == 0, "stage double slash");
    check(diagd_valid_stage_rel("diag/_stage/./x") == 0, "stage dot component");
    check(diagd_valid_stage_rel("diag/_stage/x/") == 0, "stage trailing slash");
    check(diagd_valid_stage_rel("diag/_stage/x?") == 0, "stage query char");
    memset(big, 'a', 513);
    big[513] = '\0';
    check(diagd_valid_stage_rel(big) == 0, "stage too long");

    check(diagd_valid_cdhash40(kHashA) == 1, "cdhash lower hex");
    check(diagd_valid_cdhash40("0123456789ABCDEF0123456789ABCDEF01234567") == 1,
          "cdhash upper hex");
    check(diagd_valid_cdhash40(NULL) == 0, "cdhash NULL");
    check(diagd_valid_cdhash40("") == 0, "cdhash empty");
    check(diagd_valid_cdhash40("0123456789abcdef0123456789abcdef0123456") == 0,
          "cdhash 39 chars");
    check(diagd_valid_cdhash40("0123456789abcdef0123456789abcdef012345678") == 0,
          "cdhash 41 chars");
    check(diagd_valid_cdhash40("0123456789abcdef0123456789abcdef0123456g") == 0,
          "cdhash non-hex");

    check(diagd_valid_hex64(
              "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef") == 1,
          "hex64 valid");
    check(diagd_valid_hex64(NULL) == 0, "hex64 NULL");
    check(diagd_valid_hex64(
              "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcde") == 0,
          "hex64 63 chars");
    check(diagd_valid_hex64(
              "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0") == 0,
          "hex64 65 chars");
    check(diagd_valid_hex64(
              "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdeg") == 0,
          "hex64 non-hex");

    check(diagd_valid_bundle_rel("Info.plist") == 1, "bundle_rel simple");
    check(diagd_valid_bundle_rel("DaguDiag") == 1, "bundle_rel executable");
    check(diagd_valid_bundle_rel("_CodeSignature/CodeResources") == 1, "bundle_rel nested");
    check(diagd_valid_bundle_rel("Resources/zh-Hans.lproj/Localizable.strings") == 1,
          "bundle_rel localized");
    check(diagd_valid_bundle_rel("a b.txt") == 1, "bundle_rel space");
    check(diagd_valid_bundle_rel("data/\xe6\xb8\xa9.bin") == 1, "bundle_rel UTF-8");
    check(diagd_valid_bundle_rel(NULL) == 0, "bundle_rel NULL");
    check(diagd_valid_bundle_rel("") == 0, "bundle_rel empty");
    check(diagd_valid_bundle_rel("/abs") == 0, "bundle_rel absolute");
    check(diagd_valid_bundle_rel("a/../b") == 0, "bundle_rel dotdot");
    check(diagd_valid_bundle_rel("..") == 0, "bundle_rel dots");
    check(diagd_valid_bundle_rel("a//b") == 0, "bundle_rel double slash");
    check(diagd_valid_bundle_rel("a/") == 0, "bundle_rel trailing slash");
    check(diagd_valid_bundle_rel("a\\b") == 0, "bundle_rel backslash");
    check(diagd_valid_bundle_rel("a:b") == 0, "bundle_rel colon");
    check(diagd_valid_bundle_rel("a/./b") == 0, "bundle_rel dot component");
    check(diagd_valid_bundle_rel("a\nb") == 0, "bundle_rel newline");
    check(diagd_valid_bundle_rel("a\x01b") == 0, "bundle_rel control");
    memset(big, 'a', 513);
    big[513] = '\0';
    check(diagd_valid_bundle_rel(big) == 0, "bundle_rel too long");

    check(diagd_valid_app_path(kAppPathA) == 1, "app_path valid A");
    check(diagd_valid_app_path(kAppPathB) == 1, "app_path valid B");
    check(diagd_valid_app_path(NULL) == 0, "app_path NULL");
    check(diagd_valid_app_path("") == 0, "app_path empty");
    check(diagd_valid_app_path("/private/var/db/dagu/trusted.tsv") == 0, "app_path wrong prefix");
    check(diagd_valid_app_path(
              "/private/var/containers/Bundle/Application/x/App") == 0,
          "app_path no .app suffix");
    check(diagd_valid_app_path(
              "/private/var/containers/Bundle/Application/x/App.app/") == 0,
          "app_path trailing slash");
    check(diagd_valid_app_path(
              "/private/var/containers/Bundle/Application/x/y/App.app") == 0,
          "app_path extra component");
    check(diagd_valid_app_path(
              "/private/var/containers/Bundle/Application/x/../App.app") == 0,
          "app_path traversal");
    check(diagd_valid_app_path(
              "/private/var/containers/Bundle/Application/x/App.app!") == 0,
          "app_path bad char");
    check(diagd_valid_app_path(
              "/private/var/containers/Bundle/Application/x/.app") == 0,
          "app_path bare .app");
    check(diagd_valid_app_path("/private/var/containers/Bundle/Application/") == 0,
          "app_path root only");

    check(diagd_normalize_app_name("DaguDiag", name, sizeof(name)) == 1 &&
          strcmp(name, "DaguDiag.app") == 0, "app_name adds .app");
    check(diagd_normalize_app_name("DaguDiag.app", name, sizeof(name)) == 1 &&
          strcmp(name, "DaguDiag.app") == 0, "app_name keeps .app");
    check(diagd_normalize_app_name("A.B", name, sizeof(name)) == 1 &&
          strcmp(name, "A.B.app") == 0, "app_name dotted stem");
    check(diagd_normalize_app_name("A.APP", name, sizeof(name)) == 1 &&
          strcmp(name, "A.APP.app") == 0, "app_name appends after .APP");
    check(diagd_normalize_app_name(NULL, name, sizeof(name)) == 0, "app_name NULL");
    check(diagd_normalize_app_name("X", NULL, 8) == 0, "app_name NULL out");
    check(diagd_normalize_app_name("X", name, 0) == 0, "app_name zero cap");
    check(diagd_normalize_app_name("", name, sizeof(name)) == 0, "app_name empty");
    check(diagd_normalize_app_name(".", name, sizeof(name)) == 0, "app_name dot");
    check(diagd_normalize_app_name("..", name, sizeof(name)) == 0, "app_name dotdot");
    check(diagd_normalize_app_name(".app", name, sizeof(name)) == 0, "app_name leading dot");
    check(diagd_normalize_app_name("a..b", name, sizeof(name)) == 0, "app_name double dot");
    check(diagd_normalize_app_name("a/b", name, sizeof(name)) == 0, "app_name slash");
    check(diagd_normalize_app_name("a b", name, sizeof(name)) == 0, "app_name space");
    check(diagd_normalize_app_name("X", name, 5) == 0, "app_name too small buffer");
    memset(big, 'a', 129);
    big[129] = '\0';
    check(diagd_normalize_app_name(big, name, sizeof(name)) == 0, "app_name too long");

    check(diagd_valid_tc_type(0x04u) == 1, "tc_type min");
    check(diagd_valid_tc_type(0x10u) == 1, "tc_type default");
    check(diagd_valid_tc_type(0x17u) == 1, "tc_type max");
    check(diagd_valid_tc_type(0x03u) == 0, "tc_type below");
    check(diagd_valid_tc_type(0x18u) == 0, "tc_type above");
    check(diagd_valid_tc_type(0u) == 0, "tc_type zero");
}

static void test_trusted_lines(void)
{
    char line[DIAGD_MAX_TRUSTED_LINE + 64];
    char longline[DIAGD_MAX_TRUSTED_LINE + 128];
    char out[DIAGD_MAX_TRUSTED_LINE + 64];
    char expected[DIAGD_MAX_TRUSTED_LINE + 64];
    diagd_trusted_entry entry;
    diagd_trusted_entry bad;
    size_t n;

    make_trusted_line(line, sizeof(line), "com.dagu.a", kHashA, "0", "0", "16", kAppPathA);
    check(diagd_trusted_parse_line(line, strlen(line), &entry) == 1, "parse line LF");
    check(strcmp(entry.bundle_id, "com.dagu.a") == 0, "parse bundle_id");
    check(strcmp(entry.cdhash, kHashA) == 0, "parse cdhash");
    check(entry.category == 0u && entry.flags == 0u && entry.tc_type == 16u, "parse numbers");
    check(strcmp(entry.app_path, kAppPathA) == 0, "parse app_path");

    make_trusted_line(line, sizeof(line), "com.dagu.a", kHashA, "7", "1", "0x10", kAppPathA);
    n = strlen(line);
    line[n - 1u] = '\r';
    line[n] = '\n';
    line[n + 1u] = '\0';
    check(diagd_trusted_parse_line(line, strlen(line), &entry) == 1, "parse line CRLF");
    check(entry.category == 7u && entry.flags == 1u && entry.tc_type == 16u,
          "parse category/flags/hex tc_type");

    make_trusted_line(line, sizeof(line), "com.dagu.a", kHashA, "0", "0", "0X10", kAppPathA);
    n = strlen(line);
    check(diagd_trusted_parse_line(line, n - 1u, &entry) == 1, "parse line without newline");
    check(diagd_trusted_parse_line(NULL, n, &entry) == 0, "parse line NULL");
    check(diagd_trusted_parse_line(line, n, NULL) == 0, "parse line NULL out");
    check(diagd_trusted_parse_line("\n", 1, &entry) == 0, "parse line blank");
    check(diagd_trusted_parse_line("\r\n", 2, &entry) == 0, "parse line blank CRLF");

    make_trusted_line(line, sizeof(line), "com.dagu.a", kHashA, "0", "0", "16", kAppPathA);
    {
        char *tab = strchr(line, '\t');
        if (tab != NULL) *tab = '\0';   /* 用 NUL 代替字段分隔符 */
        check(diagd_trusted_parse_line(line, strlen(line), &entry) == 0,
              "parse line missing tab rejected");
    }

    make_trusted_line(line, sizeof(line), "com.dagu.a", kHashA, "0", "0", "16", kAppPathA);
    {
        char *last = strrchr(line, '\t');
        if (last != NULL) *last = '\0';
        check(diagd_trusted_parse_line(line, strlen(line), &entry) == 0,
              "parse line missing field");
    }
    make_trusted_line(line, sizeof(line), "com.dagu.a", kHashA, "0", "0", "16", kAppPathA);
    {
        char extra[DIAGD_MAX_TRUSTED_LINE];
        snprintf(extra, sizeof(extra), "%sextra\n", line);
        check(diagd_trusted_parse_line(extra, strlen(extra), &entry) == 0,
              "parse line extra field");
    }
    make_trusted_line(line, sizeof(line), "a/b", kHashA, "0", "0", "16", kAppPathA);
    check(diagd_trusted_parse_line(line, strlen(line), &entry) == 0,
          "parse line bad bundle_id");
    make_trusted_line(line, sizeof(line), "com.dagu.a", "short", "0", "0", "16", kAppPathA);
    check(diagd_trusted_parse_line(line, strlen(line), &entry) == 0,
          "parse line bad cdhash");
    make_trusted_line(line, sizeof(line), "com.dagu.a", kHashA, "256", "0", "16", kAppPathA);
    check(diagd_trusted_parse_line(line, strlen(line), &entry) == 0,
          "parse line category > 255");
    make_trusted_line(line, sizeof(line), "com.dagu.a", kHashA, "x", "0", "16", kAppPathA);
    check(diagd_trusted_parse_line(line, strlen(line), &entry) == 0,
          "parse line category non-digit");
    make_trusted_line(line, sizeof(line), "com.dagu.a", kHashA, "0", "1000", "16", kAppPathA);
    check(diagd_trusted_parse_line(line, strlen(line), &entry) == 0,
          "parse line flags > 255");
    make_trusted_line(line, sizeof(line), "com.dagu.a", kHashA, "0", "", "16", kAppPathA);
    check(diagd_trusted_parse_line(line, strlen(line), &entry) == 0,
          "parse line empty flags");
    make_trusted_line(line, sizeof(line), "com.dagu.a", kHashA, "0", "0", "0x03", kAppPathA);
    check(diagd_trusted_parse_line(line, strlen(line), &entry) == 0,
          "parse line non-loadable tc_type");
    make_trusted_line(line, sizeof(line), "com.dagu.a", kHashA, "0", "0", "0x100", kAppPathA);
    check(diagd_trusted_parse_line(line, strlen(line), &entry) == 0,
          "parse line tc_type too long");
    make_trusted_line(line, sizeof(line), "com.dagu.a", kHashA, "0", "0", "0x1g", kAppPathA);
    check(diagd_trusted_parse_line(line, strlen(line), &entry) == 0,
          "parse line tc_type bad hex");
    make_trusted_line(line, sizeof(line), "com.dagu.a", kHashA, "0", "0", "", kAppPathA);
    check(diagd_trusted_parse_line(line, strlen(line), &entry) == 0,
          "parse line empty tc_type");
    make_trusted_line(line, sizeof(line), "com.dagu.a", kHashA, "0", "0", "16",
                      "/private/var/db/dagu/trusted.tsv");
    check(diagd_trusted_parse_line(line, strlen(line), &entry) == 0,
          "parse line app_path wrong prefix");
    memset(longline, 'a', sizeof(longline) - 1u);
    longline[sizeof(longline) - 1u] = '\0';
    check(diagd_trusted_parse_line(longline, strlen(longline), &entry) == 0,
          "parse line over max length");

    {
        diagd_trusted_entry good;
        memset(&good, 0, sizeof(good));
        snprintf(good.bundle_id, sizeof(good.bundle_id), "com.dagu.a");
        snprintf(good.cdhash, sizeof(good.cdhash), "%s", kHashA);
        good.category = 0u;
        good.flags = 0u;
        good.tc_type = 16u;
        snprintf(good.app_path, sizeof(good.app_path), "%s", kAppPathA);
        n = diagd_trusted_format_line(&good, out, sizeof(out));
        snprintf(expected, sizeof(expected), "com.dagu.a\t%s\t0\t0\t16\t%s\n", kHashA,
                 kAppPathA);
        check(n == strlen(expected) && strcmp(out, expected) == 0, "format line");
        check(diagd_trusted_format_line(&good, out, n) == 0, "format line exact cap too small");
        check(diagd_trusted_format_line(&good, out, n + 1u) == n,
              "format line cap n+1 works");
        check(diagd_trusted_format_line(NULL, out, sizeof(out)) == 0, "format line NULL entry");
        check(diagd_trusted_format_line(&good, NULL, sizeof(out)) == 0,
              "format line NULL out");
        check(diagd_trusted_format_line(&good, out, 0) == 0, "format line zero cap");
        bad = good;
        snprintf(bad.bundle_id, sizeof(bad.bundle_id), "a/b");
        check(diagd_trusted_format_line(&bad, out, sizeof(out)) == 0,
              "format line bad bundle_id");
        bad = good;
        snprintf(bad.cdhash, sizeof(bad.cdhash), "zz");
        check(diagd_trusted_format_line(&bad, out, sizeof(out)) == 0,
              "format line bad cdhash");
        bad = good;
        bad.category = 256u;
        check(diagd_trusted_format_line(&bad, out, sizeof(out)) == 0,
              "format line bad category");
        bad = good;
        bad.flags = 256u;
        check(diagd_trusted_format_line(&bad, out, sizeof(out)) == 0,
              "format line bad flags");
        bad = good;
        bad.tc_type = 3u;
        check(diagd_trusted_format_line(&bad, out, sizeof(out)) == 0,
              "format line bad tc_type");
        bad = good;
        snprintf(bad.app_path, sizeof(bad.app_path), "/tmp/App.app");
        check(diagd_trusted_format_line(&bad, out, sizeof(out)) == 0,
              "format line bad app_path");
    }
}

static void test_trusted_ledger(void)
{
    char line_a[DIAGD_MAX_TRUSTED_LINE], line_b[DIAGD_MAX_TRUSTED_LINE];
    char line_c[DIAGD_MAX_TRUSTED_LINE];
    char line_b_canon[DIAGD_MAX_TRUSTED_LINE];
    char tsv[4 * DIAGD_MAX_TRUSTED_LINE];
    char out[4 * DIAGD_MAX_TRUSTED_LINE];
    char expected[4 * DIAGD_MAX_TRUSTED_LINE];
    diagd_trusted_entry entry_a, entry_b, entry_c;
    char small[64];
    size_t len, n;

    make_trusted_line(line_a, sizeof(line_a), "com.dagu.a", kHashA, "0", "0", "16", kAppPathA);
    make_trusted_line(line_b, sizeof(line_b), "com.dagu.a", kHashB, "7", "1", "0x10", kAppPathA);
    make_trusted_line(line_c, sizeof(line_c), "com.dagu.b", kHashC, "0", "0", "16", kAppPathB);
    make_trusted_line(line_b_canon, sizeof(line_b_canon), "com.dagu.a", kHashB, "7", "1", "16",
                      kAppPathA);
    snprintf(tsv, sizeof(tsv), "%s%s%s", line_a, line_b, line_c);
    len = strlen(tsv);

    check(diagd_trusted_parse_line(line_a, strlen(line_a), &entry_a) == 1,
          "ledger parse entry A");
    check(diagd_trusted_parse_line(line_b, strlen(line_b), &entry_b) == 1,
          "ledger parse entry B");
    check(diagd_trusted_parse_line(line_c, strlen(line_c), &entry_c) == 1,
          "ledger parse entry C");

    n = diagd_trusted_remove(tsv, len, "com.dagu.a", out, sizeof(out));
    snprintf(expected, sizeof(expected), "com.dagu.b\t%s\t0\t0\t16\t%s\n", kHashC, kAppPathB);
    check(n == strlen(expected) && strcmp(out, expected) == 0, "remove com.dagu.a");
    n = diagd_trusted_remove(tsv, len, "com.dagu.b", out, sizeof(out));
    snprintf(expected, sizeof(expected), "%s%s", line_a, line_b_canon);
    check(n == strlen(expected) && strcmp(out, expected) == 0, "remove com.dagu.b");
    n = diagd_trusted_remove(tsv, len, "com.dagu.missing", out, sizeof(out));
    snprintf(expected, sizeof(expected), "%s%s%s", line_a, line_b_canon, line_c);
    check(n == strlen(expected) && strcmp(out, expected) == 0, "remove missing keeps all");
    check(diagd_trusted_remove(tsv, len, "a/b", out, sizeof(out)) == DIAGD_LEDGER_ERROR,
          "remove bad bundle id");
    check(diagd_trusted_remove(tsv, len, "com.dagu.a", out, 4) == DIAGD_LEDGER_ERROR,
          "remove overflow");
    check(diagd_trusted_remove(tsv, len, "com.dagu.a", NULL, sizeof(out)) ==
              DIAGD_LEDGER_ERROR,
          "remove NULL out");
    check(diagd_trusted_remove(NULL, 0, "com.dagu.a", out, sizeof(out)) == 0,
          "remove empty tsv");
    {
        char with_junk[4 * DIAGD_MAX_TRUSTED_LINE];
        snprintf(with_junk, sizeof(with_junk), "junk line\n%s%s", line_b, line_c);
        n = diagd_trusted_remove(with_junk, strlen(with_junk), "com.dagu.a", out,
                                 sizeof(out));
        snprintf(expected, sizeof(expected), "%s", line_c);
        check(n == strlen(expected) && strcmp(out, expected) == 0,
              "remove drops malformed lines");
    }
    {
        /* 规范化：tc_type 0x10 落盘成十进制 16，坏行/空行丢弃。 */
        char hexline[DIAGD_MAX_TRUSTED_LINE];
        char input[2 * DIAGD_MAX_TRUSTED_LINE];
        make_trusted_line(hexline, sizeof(hexline), "com.dagu.a", kHashA, "0", "0", "0x10",
                          kAppPathA);
        snprintf(input, sizeof(input), "\n%s\r\n%s", hexline, line_c);
        n = diagd_trusted_filter(input, strlen(input), NULL, out, sizeof(out));
        snprintf(expected, sizeof(expected), "%s%s", line_a, line_c);
        check(n == strlen(expected) && strcmp(out, expected) == 0,
              "filter NULL canonicalizes valid lines");
    }

    n = diagd_trusted_filter(tsv, len, "com.dagu.a", out, sizeof(out));
    snprintf(expected, sizeof(expected), "%s%s", line_a, line_b_canon);
    check(n == strlen(expected) && strcmp(out, expected) == 0, "filter matching bundle");
    n = diagd_trusted_filter(tsv, len, "com.dagu.missing", out, sizeof(out));
    check(n == 0u && out[0] == '\0', "filter missing bundle empty");
    check(diagd_trusted_filter(tsv, len, "a/b", out, sizeof(out)) == DIAGD_LEDGER_ERROR,
          "filter bad bundle id");
    check(diagd_trusted_filter(tsv, len, "com.dagu.a", small, sizeof(small)) ==
              DIAGD_LEDGER_ERROR,
          "filter overflow");
    check(diagd_trusted_filter(NULL, 0, NULL, out, sizeof(out)) == 0,
          "filter empty tsv all");
    check(diagd_trusted_filter(tsv, len, "com.dagu.a", NULL, sizeof(out)) ==
              DIAGD_LEDGER_ERROR,
          "filter NULL out");

    n = diagd_trusted_add(NULL, 0, &entry_a, out, sizeof(out));
    check(n == strlen(line_a) && strcmp(out, line_a) == 0, "add to empty");
    n = diagd_trusted_add(line_a, strlen(line_a), &entry_c, out, sizeof(out));
    snprintf(expected, sizeof(expected), "%s%s", line_a, line_c);
    check(n == strlen(expected) && strcmp(out, expected) == 0, "add after newline");
    n = diagd_trusted_add("junk-without-newline", 20, &entry_c, out, sizeof(out));
    snprintf(expected, sizeof(expected), "junk-without-newline\n%s", line_c);
    check(n == strlen(expected) && strcmp(out, expected) == 0,
          "add adds missing separator newline");
    check(diagd_trusted_add(line_a, strlen(line_a), NULL, out, sizeof(out)) ==
              DIAGD_LEDGER_ERROR,
          "add NULL entry");
    check(diagd_trusted_add(line_a, strlen(line_a), &entry_a, NULL, sizeof(out)) ==
              DIAGD_LEDGER_ERROR,
          "add NULL out");
    {
        diagd_trusted_entry bad = entry_a;
        snprintf(bad.bundle_id, sizeof(bad.bundle_id), "a/b");
        check(diagd_trusted_add(NULL, 0, &bad, out, sizeof(out)) == DIAGD_LEDGER_ERROR,
              "add invalid entry");
    }
    check(diagd_trusted_add(line_a, strlen(line_a), &entry_c, small, sizeof(small)) ==
              DIAGD_LEDGER_ERROR,
          "add overflow");
    {
        /* out == tsv 原地追加。 */
        char inplace[2 * DIAGD_MAX_TRUSTED_LINE];
        snprintf(inplace, sizeof(inplace), "%s", line_a);
        n = diagd_trusted_add(inplace, strlen(inplace), &entry_c, inplace, sizeof(inplace));
        snprintf(expected, sizeof(expected), "%s%s", line_a, line_c);
        check(n == strlen(expected) && strcmp(inplace, expected) == 0,
              "add in-place out == tsv");
    }
    {
        char near_full[DIAGD_MAX_TRUSTED_LINE];
        size_t cap_len = strlen(line_c);
        memset(near_full, 'x', sizeof(near_full));
        check(diagd_trusted_add(near_full, 0, &entry_c, out, cap_len) == DIAGD_LEDGER_ERROR,
              "add exactly cap too small");
        check(diagd_trusted_add(near_full, 0, &entry_c, out, cap_len + 1u) == cap_len,
              "add cap n+1 works");
    }

    /* JSON 列表：分组、顺序、去重、坏行忽略、转义与错误。 */
    check(diagd_trusted_json(NULL, 0, out, sizeof(out)) != DIAGD_LEDGER_ERROR &&
              strcmp(out, "{\"ok\":true,\"apps\":[]}") == 0,
          "json empty");
    snprintf(tsv, sizeof(tsv), "%s%s%s%s%s", line_a, line_b, line_b,
             line_c, "bad line\n");
    len = strlen(tsv);
    n = diagd_trusted_json(tsv, len, out, sizeof(out));
    snprintf(expected, sizeof(expected),
             "{\"ok\":true,\"apps\":[{\"bundle_id\":\"com.dagu.a\",\"path\":\"%s\","
             "\"cdhashes\":[\"%s\",\"%s\"]},{\"bundle_id\":\"com.dagu.b\",\"path\":\"%s\","
             "\"cdhashes\":[\"%s\"]}]}",
             kAppPathA, kHashA, kHashB, kAppPathB, kHashC);
    check(n == strlen(expected) && strcmp(out, expected) == 0, "json grouping and dedupe");
    check(diagd_trusted_json(tsv, len, small, sizeof(small)) == DIAGD_LEDGER_ERROR,
          "json overflow");
    check(diagd_trusted_json(tsv, len, NULL, sizeof(out)) == DIAGD_LEDGER_ERROR,
          "json NULL out");
    check(diagd_trusted_json(tsv, len, out, 0) == DIAGD_LEDGER_ERROR, "json zero cap");
    {
        /* 129 个不同 bundle -> 超过 128 组上限。 */
        static char many[400 * 1024];
        static char bigout[600 * 1024];
        size_t used = 0;
        int i;
        for (i = 0; i < (int)DIAGD_MAX_TRUSTED_ENTRIES + 1; ++i) {
            char l[DIAGD_MAX_TRUSTED_LINE];
            make_trusted_line(l, sizeof(l), "com.dagu.app", kHashA, "0", "0", "16",
                              kAppPathA);
            {
                char id[64];
                snprintf(id, sizeof(id), "com.dagu.app%d", i);
                snprintf(l, sizeof(l), "%s\t%s\t0\t0\t16\t%s\n", id, kHashA, kAppPathA);
            }
            used += (size_t)snprintf(many + used, sizeof(many) - used, "%s", l);
        }
        check(diagd_trusted_json(many, used, bigout, sizeof(bigout)) ==
                  DIAGD_LEDGER_ERROR,
              "json more than 128 unique bundles");
        /* 128 个不同 bundle 仍能输出。 */
        {
            size_t used2 = 0;
            for (i = 0; i < (int)DIAGD_MAX_TRUSTED_ENTRIES; ++i) {
                char l[DIAGD_MAX_TRUSTED_LINE];
                char id[64];
                snprintf(id, sizeof(id), "com.dagu.app%d", i);
                snprintf(l, sizeof(l), "%s\t%s\t0\t0\t16\t%s\n", id, kHashA, kAppPathA);
                used2 += (size_t)snprintf(many + used2, sizeof(many) - used2, "%s", l);
            }
            check(diagd_trusted_json(many, used2, bigout, sizeof(bigout)) !=
                      DIAGD_LEDGER_ERROR,
                  "json exactly 128 unique bundles");
        }
    }
}

/* ================================================================ /api/osd */
static int read_text_file(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY);
    ssize_t n;

    if (fd < 0 || cap == 0u) {
        if (fd >= 0) (void)close(fd);
        return -1;
    }
    n = read(fd, buf, cap - 1u);
    (void)close(fd);
    if (n < 0) return -1;
    buf[n] = '\0';
    return (int)n;
}

static void test_osd_config(void)
{
    diagd_osd_config cfg;
    char out[2048];
    char err[256];
    char filebuf[2048];
    char dir[] = "/tmp/dagu-osd-host.XXXXXX";
    char config_path[512];
    char enable_path[512];
    char diag_dir[512];
    size_t n;
    int present;

    /* 1. 默认值必须与 App 侧契约逐项一致。 */
    diagd_osd_config_defaults(&cfg);
    check(cfg.enabled == 0, "osd default enabled false");
    check(strcmp(cfg.preset, "compact") == 0, "osd default preset compact");
    check(cfg.scale == 1.25, "osd default scale 1.25");
    check(cfg.opacity == 0.78, "osd default opacity 0.78");
    check(cfg.x == 0.03 && cfg.y == 0.04, "osd default x/y 0.03/0.04");
    check(cfg.follow_rotation == 1, "osd default followRotation true");
    check(cfg.refresh_hz == 1, "osd default refreshHz 1");
    check(cfg.show_fps == 1 && cfg.show_cpu == 1 && cfg.show_gpu == 1 && cfg.show_vpu == 1 &&
              cfg.show_power == 1,
          "osd default showFps/Cpu/Gpu/Vpu/Power true");
    check(cfg.show_mem == 0, "osd default showMem false");

    /* 2. 空对象：全部落默认值，且不触碰 enabled 标记。 */
    present = 7;
    check(diagd_osd_config_parse("{}", 2, &cfg, &present) == 0, "osd parse empty object");
    check(present == 0, "osd empty object has no enabled key");
    check(cfg.enabled == 0 && strcmp(cfg.preset, "compact") == 0 && cfg.scale == 1.25 &&
              cfg.opacity == 0.78 && cfg.x == 0.03 && cfg.y == 0.04 && cfg.follow_rotation == 1 &&
              cfg.refresh_hz == 1 && cfg.show_fps == 1 && cfg.show_cpu == 1 && cfg.show_gpu == 1 &&
              cfg.show_vpu == 1 && cfg.show_power == 1 && cfg.show_mem == 0,
          "osd empty object fills every default");

    n = diagd_osd_config_json(&cfg, out, sizeof(out));
    check(n > 0, "osd default config json non-empty");
    check_contains(out, "\"enabled\":false", "osd json enabled");
    check_contains(out, "\"preset\":\"compact\"", "osd json preset");
    check_contains(out, "\"scale\":1.25", "osd json scale");
    check_contains(out, "\"opacity\":0.78", "osd json opacity");
    check_contains(out, "\"x\":0.03", "osd json x");
    check_contains(out, "\"y\":0.04", "osd json y");
    check_contains(out, "\"followRotation\":true", "osd json followRotation");
    check_contains(out, "\"refreshHz\":1", "osd json refreshHz");
    check_contains(out, "\"showFps\":true", "osd json showFps");
    check_contains(out, "\"showMem\":false", "osd json showMem");
    check(diagd_osd_config_json(&cfg, out, 16) == 0, "osd config json small cap -> 0");

    /* 3. 完整合法配置。 */
    {
        const char *full =
            "{\"enabled\":true,\"preset\":\"standard\",\"scale\":1.5,\"opacity\":0.5,"
            "\"x\":0.2,\"y\":0.9,\"followRotation\":false,\"refreshHz\":2,"
            "\"showFps\":false,\"showCpu\":false,\"showGpu\":true,\"showVpu\":false,"
            "\"showPower\":true,\"showMem\":true}";
        present = 0;
        check(diagd_osd_config_parse(full, strlen(full), &cfg, &present) == 0,
              "osd parse full config");
        check(present == 1 && cfg.enabled == 1, "osd full enabled present + true");
        check(strcmp(cfg.preset, "standard") == 0, "osd full preset standard");
        check(cfg.scale == 1.5 && cfg.opacity == 0.5 && cfg.x == 0.2 && cfg.y == 0.9,
              "osd full numeric fields");
        check(cfg.follow_rotation == 0 && cfg.refresh_hz == 2, "osd full rotation/refresh");
        check(cfg.show_fps == 0 && cfg.show_cpu == 0 && cfg.show_gpu == 1 &&
                  cfg.show_vpu == 0 && cfg.show_power == 1 && cfg.show_mem == 1,
              "osd full show flags");
    }

    /* 4. 边界夹紧：下界与上界。 */
    {
        const char *low =
            "{\"scale\":0.1,\"opacity\":0.1,\"x\":-1,\"y\":-0.5,\"refreshHz\":0}";
        check(diagd_osd_config_parse(low, strlen(low), &cfg, NULL) == 0, "osd parse low bounds");
        check(cfg.scale == 0.75, "osd scale clamped to 0.75");
        check(cfg.opacity == 0.30, "osd opacity clamped to 0.30");
        check(cfg.x == 0.0 && cfg.y == 0.0, "osd x/y clamped to 0");
        check(cfg.refresh_hz == 1, "osd refreshHz 0 -> 1");
    }
    {
        const char *high =
            "{\"scale\":9,\"opacity\":2,\"x\":1.7,\"y\":5,\"refreshHz\":99}";
        check(diagd_osd_config_parse(high, strlen(high), &cfg, NULL) == 0,
              "osd parse high bounds");
        check(cfg.scale == 2.0, "osd scale clamped to 2.0");
        check(cfg.opacity == 0.95, "osd opacity clamped to 0.95");
        check(cfg.x == 1.0 && cfg.y == 1.0, "osd x/y clamped to 1");
        check(cfg.refresh_hz == 20, "osd refreshHz 99 -> 20");
    }

    /* 4b. refreshHz 5 档（1/2/5/10/20）正常解析 + 最近档位吸附。 */
    {
        static const struct {
            const char *json;
            int hz;
        } cases[] = {
            {"{\"refreshHz\":1}", 1},
            {"{\"refreshHz\":2}", 2},
            {"{\"refreshHz\":5}", 5},
            {"{\"refreshHz\":10}", 10},
            {"{\"refreshHz\":20}", 20},
            {"{\"refreshHz\":0}", 1},
            {"{\"refreshHz\":-3}", 1},
            {"{\"refreshHz\":99}", 20},
            {"{\"refreshHz\":1.49}", 1},
            {"{\"refreshHz\":3}", 2},
            {"{\"refreshHz\":3.4}", 2},
            {"{\"refreshHz\":4}", 5},
            {"{\"refreshHz\":7}", 5},
            {"{\"refreshHz\":7.5}", 10},
            {"{\"refreshHz\":8}", 10},
            {"{\"refreshHz\":14}", 10},
            {"{\"refreshHz\":14.9}", 10},
            {"{\"refreshHz\":15}", 20},
            {"{\"refreshHz\":15.0}", 20},
        };
        size_t i;

        for (i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
            check(diagd_osd_config_parse(cases[i].json, strlen(cases[i].json), &cfg, NULL) == 0,
                  "osd refreshHz snap parse ok");
            check(cfg.refresh_hz == cases[i].hz, "osd refreshHz snap parse value");
        }
    }
    {
        static const struct {
            int in;
            int out;
        } snaps[] = {
            {0, 1},   {1, 1},   {2, 2},   {3, 2},   {4, 5},   {5, 5},   {6, 5},
            {7, 5},   {8, 10},  {10, 10}, {14, 10}, {15, 20}, {20, 20}, {99, 20},
        };
        size_t i;

        for (i = 0; i < sizeof(snaps) / sizeof(snaps[0]); ++i) {
            diagd_osd_config_defaults(&cfg);
            cfg.refresh_hz = snaps[i].in;
            diagd_osd_config_normalize(&cfg);
            check(cfg.refresh_hz == snaps[i].out, "osd normalize refreshHz snap value");
        }
    }
    {
        diagd_osd_config_defaults(&cfg);
        cfg.refresh_hz = 20;
        n = diagd_osd_config_json(&cfg, out, sizeof(out));
        check(n > 0 && strstr(out, "\"refreshHz\":20") != NULL,
              "osd json refreshHz 20 emitted");
    }

    /* 5. 非法 preset / scale / 数值 / 布尔兜底：不报错，回落各自默认值。 */
    {
        const char *bad =
            "{\"preset\":\"huge\",\"scale\":\"fast\",\"opacity\":\"x\",\"x\":null,"
            "\"refreshHz\":\"fast\",\"showCpu\":\"yes\"}";
        check(diagd_osd_config_parse(bad, strlen(bad), &cfg, &present) == 0,
              "osd parse bad values returns ok");
        check(strcmp(cfg.preset, "compact") == 0, "osd illegal preset -> compact");
        check(cfg.scale == 1.25, "osd illegal scale -> default 1.25");
        check(cfg.opacity == 0.78, "osd illegal opacity -> default 0.78");
        check(cfg.x == 0.03, "osd illegal x -> default 0.03");
        check(cfg.refresh_hz == 1, "osd illegal refreshHz -> default 1");
        check(cfg.show_cpu == 1, "osd illegal bool -> default true");
        check(present == 0, "osd missing enabled leaves marker alone");
    }
    {
        const char *bare = "{\"preset\":standard,\"scale\":1e0}";
        check(diagd_osd_config_parse(bare, strlen(bare), &cfg, NULL) == 0,
              "osd parse bare tokens returns ok");
        check(strcmp(cfg.preset, "compact") == 0, "osd unquoted preset -> default");
        check(cfg.scale == 1.0, "osd exponent scale accepted within range");
    }

    /* 6. NaN/Inf 不进入 JSON，规范化时回落默认。 */
    {
        diagd_osd_config_defaults(&cfg);
        cfg.scale = NAN;
        cfg.opacity = INFINITY;
        cfg.x = -INFINITY;
        cfg.y = 0.5;
        cfg.show_mem = 42;
        diagd_osd_config_normalize(&cfg);
        check(cfg.scale == 1.25, "osd NaN scale -> default");
        check(cfg.opacity == 0.78, "osd Inf opacity -> default");
        check(cfg.x == 0.03, "osd -Inf x -> default");
        check(cfg.y == 0.5, "osd valid y preserved");
        check(cfg.show_mem == 1, "osd bool normalized to 0/1");
        n = diagd_osd_config_json(&cfg, out, sizeof(out));
        check(n > 0 && strstr(out, "nan") == NULL && strstr(out, "inf") == NULL,
              "osd json never emits nan/inf");
    }

    /* 7. 非对象 body 拒绝。 */
    {
        diagd_osd_config_defaults(&cfg);
        check(diagd_osd_config_parse("[]", 2, &cfg, &present) == -1, "osd parse rejects array");
        check(diagd_osd_config_parse("", 0, &cfg, &present) == -1, "osd parse rejects empty");
        check(diagd_osd_config_parse("not json", 8, &cfg, &present) == -1,
              "osd parse rejects garbage");
        check(diagd_osd_config_parse(NULL, 0, &cfg, &present) == -1, "osd parse rejects NULL");
        check(cfg.scale == 1.25, "osd rejected parse still yields defaults");
    }

    /* 8. GET/POST 同构状态 JSON。 */
    {
        diagd_osd_config_defaults(&cfg);
        n = diagd_osd_status_json(&cfg, 1, 1, out, sizeof(out));
        check(n > 0, "osd status json non-empty");
        check_contains(out, "\"ok\":true", "osd status ok");
        check_contains(out, "\"daemonInstalled\":true", "osd status daemonInstalled");
        check_contains(out, "\"enabled\":true", "osd status enabled");
        check_contains(out, "\"config\":{", "osd status config object");
        n = diagd_osd_status_json(&cfg, 0, 0, out, sizeof(out));
        check(n > 0, "osd status json unhealthy non-empty");
        check_contains(out, "\"daemonInstalled\":false", "osd status daemonInstalled false");
        check_contains(out, "\"enabled\":false", "osd status enabled false");
        check(diagd_osd_status_json(&cfg, 1, 1, out, 16) == 0,
              "osd status small cap -> 0");
    }

    /* 9. 文件读写 + enabled 标记同步（用 /tmp 临时目录）。 */
    {
        char *made = mkdtemp(dir);
        check(made != NULL, "osd mkdtemp");
        if (made != NULL) {
            (void)snprintf(config_path, sizeof(config_path), "%s/diag/osd.json", dir);
            (void)snprintf(enable_path, sizeof(enable_path), "%s/diag/osd.enable", dir);
            (void)snprintf(diag_dir, sizeof(diag_dir), "%s/diag", dir);

            /* 缺失 osd.json -> 默认值。 */
            check(diagd_osd_read_config(config_path, &cfg) == 0, "osd read missing -> 0");
            check(cfg.scale == 1.25 && cfg.enabled == 0 && strcmp(cfg.preset, "compact") == 0,
                  "osd read missing yields defaults");

            /* 首次保存：自动建 diag/ 目录、原子写 osd.json、创建 osd.enable（内容 "1\n"）。 */
            diagd_osd_config_defaults(&cfg);
            cfg.enabled = 1;
            (void)snprintf(cfg.preset, sizeof(cfg.preset), "%s", "minimal");
            cfg.scale = 1.75;
            cfg.opacity = 0.5;
            cfg.follow_rotation = 0;
            cfg.refresh_hz = 10;
            cfg.show_mem = 1;
            check(diagd_osd_save(config_path, enable_path, &cfg, 1, err, sizeof(err)) == 0,
                  "osd save enable");
            check(access(config_path, F_OK) == 0, "osd save wrote config file");
            check(access(enable_path, F_OK) == 0, "osd save created enable marker");
            check(read_text_file(enable_path, filebuf, sizeof(filebuf)) == 2 &&
                      strcmp(filebuf, "1\n") == 0,
                  "osd enable marker contains 1\\n");
            check(diagd_osd_read_config(config_path, &cfg) == 1, "osd read saved -> 1");
            check(cfg.enabled == 1 && strcmp(cfg.preset, "minimal") == 0 &&
                      cfg.scale == 1.75 && cfg.opacity == 0.5 && cfg.follow_rotation == 0 &&
                      cfg.refresh_hz == 10 && cfg.show_mem == 1,
                  "osd saved config round-trips normalized values");
            check(read_text_file(config_path, filebuf, sizeof(filebuf)) > 0 &&
                      filebuf[strlen(filebuf) - 1u] == '\n',
                  "osd config file ends with newline");

            /* enabled=false：删除标记，并写回 config.enabled=false。 */
            cfg.enabled = 0;
            check(diagd_osd_save(config_path, enable_path, &cfg, 1, err, sizeof(err)) == 0,
                  "osd save disable");
            check(access(enable_path, F_OK) != 0, "osd save removed enable marker");
            check(diagd_osd_read_config(config_path, &cfg) == 1 && cfg.enabled == 0,
                  "osd disabled config persisted");

            /* 请求不含 enabled：只改配置，不创建标记。 */
            cfg.enabled = 1;
            check(diagd_osd_save(config_path, enable_path, &cfg, 0, err, sizeof(err)) == 0,
                  "osd save without enabled field");
            check(access(enable_path, F_OK) != 0,
                  "osd save without enabled does not create marker");
            check(diagd_osd_read_config(config_path, &cfg) == 1 && cfg.enabled == 1,
                  "osd config still written when enabled omitted");

            /* 标记已存在时，请求不含 enabled 不能把它删掉。 */
            check(diagd_osd_save(config_path, enable_path, &cfg, 1, err, sizeof(err)) == 0,
                  "osd save re-enable");
            cfg.enabled = 0;
            check(diagd_osd_save(config_path, enable_path, &cfg, 0, err, sizeof(err)) == 0,
                  "osd save keep marker");
            check(access(enable_path, F_OK) == 0,
                  "osd save without enabled keeps existing marker");

            /* 配置内容不是 JSON 对象：读取回落默认值（0）。 */
            {
                int fd = open(config_path, O_WRONLY | O_TRUNC);
                check(fd >= 0, "osd invalid config open");
                if (fd >= 0) {
                    check(write(fd, "[]", 2) == 2, "osd invalid config write");
                    (void)close(fd);
                }
                check(diagd_osd_read_config(config_path, &cfg) == 0,
                      "osd read non-object -> 0");
                check(cfg.scale == 1.25 && cfg.enabled == 0 &&
                          strcmp(cfg.preset, "compact") == 0,
                      "osd non-object config yields defaults");
            }

            /* 参数非法。 */
            diagd_osd_config_defaults(&cfg);
            check(diagd_osd_save(NULL, enable_path, &cfg, 0, err, sizeof(err)) == -1,
                  "osd save NULL config path -> -1");
            check(diagd_osd_save(config_path, NULL, &cfg, 0, err, sizeof(err)) == -1,
                  "osd save NULL enable path -> -1");
            check(diagd_osd_read_config(NULL, &cfg) == -1, "osd read NULL path -> -1");

            (void)unlink(config_path);
            (void)unlink(enable_path);
            (void)rmdir(diag_dir);
            (void)rmdir(dir);
        }
    }
}

int main(void)
{
    test_headers_end();
    test_parse_request();
    test_url_and_query();
    test_json_escape();
    test_numbers();
    test_nodes_json();
    test_log_json();
    test_ips_names();
    test_error_json();
    test_list_json();
    test_ui_config();
    test_masks_json();
    test_json_body();
    test_header_get();
    test_app_identifiers();
    test_trusted_lines();
    test_trusted_ledger();
    test_osd_config();

    if (g_failed != 0) {
        fprintf(stderr, "test_diagd_host: %d of %d checks FAILED\n", g_failed, g_checks);
        return 1;
    }
    printf("test_diagd_host: %d checks passed\n", g_checks);
    return 0;
}
