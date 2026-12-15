/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* diagd_core host 单测：HTTP 解析 / query decode / JSON 转义 / TSV→JSON / klog 头 / .ips 名。
 *
 * 只链 diagd_core.c + libc，macOS host 直接跑（run-host-tests.sh）。
 */
#include "diagd_core.h"

#include <stdio.h>
#include <string.h>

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
    check(diagd_errno_json(13, "sysctl kern.dagu_mon_write: Permission denied", out,
                           sizeof(out)) > 0, "errno_json length");
    check(strcmp(out, "{\"ok\":false,\"errno\":13,\"error\":\"sysctl kern.dagu_mon_write: "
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
    test_masks_json();
    test_json_body();
    test_header_get();

    if (g_failed != 0) {
        fprintf(stderr, "test_diagd_host: %d of %d checks FAILED\n", g_failed, g_checks);
        return 1;
    }
    printf("test_diagd_host: %d checks passed\n", g_checks);
    return 0;
}
