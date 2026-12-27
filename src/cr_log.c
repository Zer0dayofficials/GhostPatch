#include "cr_log.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <ps5/klog.h>

#define TAIL_CAP 65536

static char g_tail[TAIL_CAP];
static size_t g_tail_len;

void cr_mkdirs(const char *path)
{
    char b[512];
    snprintf(b, sizeof b, "%s", path);
    for (char *p = b + 1; (p = strchr(p, '/')); p++)
        if (p[1]) {
            *p = '\0';
            mkdir(b, 0755);
            *p = '/';
        }
    mkdir(b, 0755);
}

static void tail_append(const char *s)
{
    size_t n = strlen(s);
    if (n >= TAIL_CAP) {
        s += n - (TAIL_CAP - 1);
        n = TAIL_CAP - 1;
    }
    if (g_tail_len + n >= TAIL_CAP) {
        size_t drop = g_tail_len + n - (TAIL_CAP - 1);
        if (drop >= g_tail_len) {
            g_tail_len = 0;
        } else {
            memmove(g_tail, g_tail + drop, g_tail_len - drop);
            g_tail_len -= drop;
        }
    }
    memcpy(g_tail + g_tail_len, s, n);
    g_tail_len += n;
    g_tail[g_tail_len] = '\0';
}

void cr_log(const char *fmt, ...)
{
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= sizeof msg) n = sizeof msg - 1;

    char line[1200];
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    int ln = snprintf(line, sizeof line, "%02d:%02d:%02d %.*s\n",
                      tm.tm_hour, tm.tm_min, tm.tm_sec, n, msg);
    if (ln <= 0) return;
    if ((size_t)ln >= sizeof line) ln = sizeof line - 1;

    tail_append(line);
    fputs(line, stdout);
    fflush(stdout);
    klog_printf("CheatRunner-ng: %.*s\n", n, msg);

    cr_mkdirs(CR_DATA_DIR);
    FILE *f = fopen(CR_LOG_PATH, "a");
    if (f) {
        fwrite(line, 1, (size_t)ln, f);
        fclose(f);
    }
}

void cr_log_tail(char *out, size_t cap)
{
    if (!out || !cap) return;
    if (g_tail_len < cap) {
        memcpy(out, g_tail, g_tail_len);
        out[g_tail_len] = '\0';
    } else {
        memcpy(out, g_tail + g_tail_len - (cap - 1), cap - 1);
        out[cap - 1] = '\0';
    }
}
