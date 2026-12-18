/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu-tcrestore —— 极简开机恢复进程。
 *
 * launchd 以 RunAtLoad=true 拉起一次：读取 /private/var/db/dagu/trusted.tsv，把每行的
 * `<cdhash40>\t<category>\t<flags>\t<tc_type>` 逐条写进 kern.dagu_tc_add，打印一行摘要后
 * 立即 exit(0)。它不常驻、不监听、不修改账本，只依赖 libc + <sys/sysctl.h>。
 * 账本文件不存在时直接返回 0（新设备第一次启动没有安装过 app）。
 */
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>

#define TRUSTED_TSV "/private/var/db/dagu/trusted.tsv"

static int is_hex_n(const char *s, size_t n)
{
    size_t i;
    if (s == NULL || n != 40u) return 0;
    for (i = 0; i < n; ++i) {
        const char c = s[i];
        const int ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                       (c >= 'A' && c <= 'F');
        if (!ok) return 0;
    }
    return 1;
}

static int dec_u8_ok(const char *s)
{
    size_t i, n = strlen(s);
    unsigned value = 0;
    if (n == 0u || n > 3u) return 0;
    for (i = 0; i < n; ++i) {
        if (s[i] < '0' || s[i] > '9') return 0;
        value = value * 10u + (unsigned)(s[i] - '0');
    }
    return value <= 255u;
}

/* 0xNN / 十进制；loadable 范围由内核 kern.dagu_tc_add 校验。 */
static int type_token_ok(const char *s)
{
    size_t i, n = strlen(s);
    if (n == 0u || n > 4u) return 0;
    if (n >= 2u && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        if (n < 3u) return 0;
        for (i = 2u; i < n; ++i) {
            const char c = s[i];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                  (c >= 'A' && c <= 'F'))) {
                return 0;
            }
        }
        return 1;
    }
    for (i = 0; i < n; ++i) {
        if (s[i] < '0' || s[i] > '9') return 0;
    }
    return 1;
}

int main(void)
{
    FILE *fp = fopen(TRUSTED_TSV, "r");
    char line[1024];
    int seen = 0, added = 0;

    if (fp == NULL) return 0;
    while (fgets(line, sizeof(line), fp) != NULL) {
        char *fields[6];
        int nf = 0;
        char *p = line;
        char *nl;

        if (strchr(line, '\n') == NULL && !feof(fp)) {   /* 超长行：整行丢弃 */
            int c;
            while ((c = fgetc(fp)) != '\n' && c != EOF) {
            }
            continue;
        }
        nl = strchr(line, '\n');
        if (nl != NULL) *nl = '\0';
        nl = strchr(line, '\r');
        if (nl != NULL) *nl = '\0';
        if (line[0] == '\0') continue;
        fields[nf++] = p;
        while (*p != '\0' && nf < 6) {
            if (*p == '\t') {
                *p = '\0';
                fields[nf++] = p + 1;
            }
            ++p;
        }
        if (nf != 6 || strchr(fields[5], '\t') != NULL) continue;
        if (!is_hex_n(fields[1], strlen(fields[1]))) continue;
        if (!dec_u8_ok(fields[2]) || !dec_u8_ok(fields[3])) continue;
        if (!type_token_ok(fields[4])) continue;
        {
            char arg[128];
            const int n = snprintf(arg, sizeof(arg), "%s\t%s\t%s\t%s\n", fields[1],
                                   fields[2], fields[3], fields[4]);
            ++seen;
            if (n > 0 && n < (int)sizeof(arg) &&
                sysctlbyname("kern.dagu_tc_add", NULL, NULL, arg, (size_t)n) == 0) {
                ++added;
            }
        }
    }
    fclose(fp);
    printf("dagu-tcrestore: restored %d/%d trusted entries\n", added, seen);
    return 0;
}
