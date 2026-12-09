/* SPDX-License-Identifier: GPL-3.0-or-later
 * Log of wlcp-bonjour. The cap (log_cap_kb, default 32 KB, at most 128 KB) covers the log and its one predecessor together: when
 * the log reaches half the cap it is renamed to <log>.old (replacing the previous one) and a new log starts. The single directory
 * level of the log is created. Free-space floor (floor_kb, the daemon passes WB_LOG_FLOOR_KB): no line is written while the log's
 * directory has less than floor_kb free or its free space cannot be read; checked at open, before every rotation and after every
 * WB_LOG_FLOOR_EVERY bytes of lines (written or not), never per line. The daemon keeps running without a log in that case. Callers mask phone
 * addresses and names before logging (wb_mask_ipv4, wb_mask_name); nothing here sees raw identifiers.
 * Repeated lines (review A-S8): the same text is written at most once per WB_LOG_REPEAT_MS; the copies in between are counted
 * and summarised as "last message repeated N times: <start of it>" once the period is over (next log call, next copy, close). */
#include "wb.h"

#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static struct {
    int fd;
    size_t size, half, since_check;
    int verbose, nospace;
    unsigned floor_kb;
    char path[256];
    char old[264];
    char dir[256];
} L = {.fd = -1};

#define WB_LOG_FLOOR_EVERY 4096u

/* 1 = the log directory has at least floor_kb free (or no floor); 0 = less, or the free space cannot be read */
static int free_ok(void)
{
    struct statvfs sv;
    if (!L.floor_kb)
        return 1;
    if (statvfs(L.dir, &sv))
        return 0;
    return (unsigned long long)sv.f_bavail * (unsigned long long)sv.f_frsize / 1024u >= L.floor_kb;
}

int wb_log_open(const char *path, unsigned cap_kb, unsigned floor_kb)
{
    struct stat st;
    char *slash;
    wb_log_close();
    if (strlen(path) >= sizeof L.path)
        return -1;
    if (cap_kb > WB_LOG_CAP_MAX_KB)
        cap_kb = WB_LOG_CAP_MAX_KB;
    L.half = (size_t)cap_kb * 1024u / 2u;
    L.floor_kb = floor_kb;
    L.since_check = 0;
    strcpy(L.path, path);
    snprintf(L.old, sizeof L.old, "%s.old", path);
    strcpy(L.dir, path);
    slash = strrchr(L.dir, '/');
    if (slash && slash != L.dir) {
        *slash = 0;
        if (mkdir(L.dir, 0755) && errno != EEXIST)
            return -1;
    } else if (slash) {
        strcpy(L.dir, "/");
    } else {
        strcpy(L.dir, ".");
    }
    L.nospace = !free_ok();
    L.fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (L.fd < 0)
        return -1;
    if (fstat(L.fd, &st)) {
        wb_log_close();
        return -1;
    }
    L.size = (size_t)st.st_size;
    return 0;
}

#define WB_LOG_REPEAT_MS 1000u
#define WB_LOG_REPEAT_SLOTS 8
static struct {
    int used;
    unsigned h, sup;
    unsigned long long last;
    char head[80];
} RL[WB_LOG_REPEAT_SLOTS];

static unsigned long long rl_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000u + (unsigned long long)ts.tv_nsec / 1000000u;
}

static void raw_line(const char *body, size_t bl);
static void rl_summary(int i)
{
    char line[160];
    int n;
    if (!RL[i].sup)
        return;
    n = snprintf(line, sizeof line, "last message repeated %u times: %s", RL[i].sup, RL[i].head);
    RL[i].sup = 0;
    if (n > 0 && (size_t)n < sizeof line)
        raw_line(line, (size_t)n);
}

void wb_log_close(void)
{
    int i;
    if (L.fd >= 0)
        for (i = 0; i < WB_LOG_REPEAT_SLOTS; i++)
            if (RL[i].used)
                rl_summary(i);
    memset(RL, 0, sizeof RL); /* a new log starts with an empty table */
    if (L.fd >= 0)
        close(L.fd);
    L.fd = -1;
}

void wb_log_set_verbose(int v) { L.verbose = v; }

static void rotate(void)
{
    close(L.fd);
    rename(L.path, L.old);
    L.fd = open(L.path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0644);
    L.size = 0;
}

/* the time stamp, body, newline; rotation at half the cap */
static void raw_line(const char *body, size_t bl)
{
    char line[512];
    struct timeval tv;
    struct tm tm;
    time_t t;
    int n;
    if (L.fd < 0)
        return;
    gettimeofday(&tv, NULL);
    t = tv.tv_sec;
    localtime_r(&t, &tm);
    n = snprintf(line, sizeof line, "%04d-%02d-%02d %02d:%02d:%02d.%03d ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                 tm.tm_hour, tm.tm_min, tm.tm_sec, (int)(tv.tv_usec / 1000));
    if (n < 0)
        return;
    if (bl > sizeof line - (size_t)n - 2)
        bl = sizeof line - (size_t)n - 2;
    memcpy(line + n, body, bl);
    n += (int)bl;
    line[n++] = '\n';
    L.since_check += (size_t)n;
    if (L.since_check >= WB_LOG_FLOOR_EVERY) {
        L.since_check = 0;
        L.nospace = !free_ok();
    }
    if (L.nospace)
        return;
    if (L.size + (size_t)n > L.half) {
        if (!free_ok()) {
            L.nospace = 1;
            return;
        }
        rotate();
    }
    if (L.fd >= 0 && write(L.fd, line, (size_t)n) == n)
        L.size += (size_t)n;
}

/* 1 = write, 0 = a copy within the period (counted) */
static int rl_pass(const char *body, size_t bl)
{
    unsigned long long now = rl_ms();
    unsigned h = 2166136261u;
    size_t k;
    int i, old = 0;
    for (i = 0; i < WB_LOG_REPEAT_SLOTS; i++)
        if (RL[i].used && RL[i].sup && now - RL[i].last >= WB_LOG_REPEAT_MS)
            rl_summary(i);
    for (k = 0; k < bl; k++)
        h = (h ^ (unsigned char)body[k]) * 16777619u;
    for (i = 0; i < WB_LOG_REPEAT_SLOTS; i++)
        if (RL[i].used && RL[i].h == h) {
            if (now - RL[i].last < WB_LOG_REPEAT_MS) {
                RL[i].sup++;
                return 0;
            }
            RL[i].last = now;
            return 1;
        }
    for (i = 0; i < WB_LOG_REPEAT_SLOTS; i++) {
        if (!RL[i].used) {
            old = i;
            break;
        }
        if (RL[i].last < RL[old].last)
            old = i;
    }
    if (RL[old].used)
        rl_summary(old);
    RL[old].used = 1;
    RL[old].h = h;
    RL[old].last = now;
    RL[old].sup = 0;
    snprintf(RL[old].head, sizeof RL[old].head, "%.*s", (int)(bl < 72 ? bl : 72), body);
    return 1;
}

static void vemit(const char *fmt, va_list ap)
{
    char body[480];
    int m;
    if (L.fd < 0)
        return;
    m = vsnprintf(body, sizeof body, fmt, ap);
    if (m < 0)
        return;
    if ((size_t)m >= sizeof body)
        m = (int)sizeof body - 1;
    if (rl_pass(body, (size_t)m))
        raw_line(body, (size_t)m);
}

void wb_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vemit(fmt, ap);
    va_end(ap);
}

void wb_logv(const char *fmt, ...)
{
    va_list ap;
    if (!L.verbose)
        return;
    va_start(ap, fmt);
    vemit(fmt, ap);
    va_end(ap);
}
