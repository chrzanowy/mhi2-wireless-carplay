/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "clog.h"
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

static int fd = -1, lvl = CL_INFO, full;
static size_t cap = 64u * 1024u, size;
static unsigned long dropped;

int cl_log_open(const char *path, unsigned cap_bytes, int level, unsigned floor_kb)
{
    struct stat st;
    struct statvfs sv;
    char dir[256], *slash;
    int flags = O_WRONLY | O_CREAT | O_APPEND;
    cl_log_close();
    lvl = level;
    cap = cap_bytes > CLOG_CAP_MAX ? CLOG_CAP_MAX : cap_bytes < 1024u ? 1024u : cap_bytes;
    full = 0;
    dropped = 0;
    if (!path || !*path) return 0;
    if (strlen(path) >= sizeof dir) return -1;
    strcpy(dir, path);
    slash = strrchr(dir, '/');
    if (slash && slash != dir) *slash = 0; else strcpy(dir, slash ? "/" : ".");
    if (floor_kb) {
        if (statvfs(dir, &sv) != 0) return -1;
        if ((unsigned long long)sv.f_bavail * (unsigned long long)sv.f_frsize / 1024u < floor_kb) return -1;
    }
    if (stat(path, &st) == 0 && (unsigned long long)st.st_size > cap / 2u) flags |= O_TRUNC;
    fd = open(path, flags, 0644);
    if (fd < 0) return -1;
    if (fstat(fd, &st) != 0) { close(fd); fd = -1; return -1; }
    size = (size_t)st.st_size;
    return 0;
}

void cl_log_close(void)
{
    if (fd >= 0) close(fd);
    fd = -1;
}

unsigned long cl_log_dropped(void) { return dropped; }

void cl_log(int level, const char *fmt, ...)
{
    static const char marker[] = "---- log full (cap reached), further lines dropped ----\n";
    char line[512];
    struct timespec ts;
    va_list ap;
    int h, n;
    size_t len;
    if (level > lvl) return;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    h = snprintf(line, sizeof line, "[%u] %c ", (unsigned)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u),
                 "EWID"[level < 0 ? 0 : level > 3 ? 3 : level]);
    va_start(ap, fmt);
    n = vsnprintf(line + h, sizeof line - (size_t)h - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    len = (size_t)h + (size_t)n;
    if (len > sizeof line - 2) len = sizeof line - 2;
    line[len++] = '\n';
    line[len] = 0;
    if (fd < 0) { fputs(line, stderr); return; }
    if (full) { dropped++; return; }
    if (size + len > cap - (sizeof marker - 1)) {
        full = 1;
        dropped++;
        if (write(fd, marker, sizeof marker - 1) > 0) size += sizeof marker - 1;
        return;
    }
    if (write(fd, line, len) == (ssize_t)len) size += len; else dropped++;
}
