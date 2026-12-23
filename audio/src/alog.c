/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "alog.h"
#include "rtp.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static FILE *lf;
static int to_stderr = 1, lvl = AL_INFO;
static unsigned long cap = ALOG_CAP_MAX, size, dropped;

int alog_open(const char *path, unsigned cap_bytes, int level)
{
    struct stat sb;
    lvl = level;
    cap = cap_bytes && cap_bytes < ALOG_CAP_MAX ? cap_bytes : ALOG_CAP_MAX;
    if (!path || !*path) { to_stderr = 1; return 0; }
    size = 0;
    if (stat(path, &sb) == 0 && (unsigned long)sb.st_size <= cap / 2) size = (unsigned long)sb.st_size;
    lf = fopen(path, size ? "a" : "w");
    if (!lf) return -1;
    to_stderr = 0;
    return 0;
}

void alog_close(void)
{
    if (lf) fclose(lf);
    lf = NULL;
    to_stderr = 1;
}

void alog(int level, const char *fmt, ...)
{
    char line[512];
    int n, h;
    int64_t now;
    va_list ap;
    if (level > lvl) return;
    now = audio_now_us(); /* once: seconds and milliseconds of the same moment */
    h = snprintf(line, sizeof line, "%lld.%03d %c ", (long long)(now / 1000000), (int)(now / 1000 % 1000),
                 "EWID"[level < 0 ? 0 : level > 3 ? 3 : level]);
    va_start(ap, fmt);
    n = vsnprintf(line + h, sizeof line - (size_t)h - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    n += h;
    if ((size_t)n > sizeof line - 2) n = (int)sizeof line - 2;
    line[n++] = '\n';
    line[n] = 0;
    if (to_stderr) { fputs(line, stderr); return; }
    if (!lf) return;
    if (size + (unsigned long)n > cap) {
        static const char full[] = "log cap reached, further lines dropped\n";
        if (dropped++ == 0 && size + sizeof full - 1 <= cap) { fputs(full, lf); fflush(lf); size += sizeof full - 1; }
        return;
    }
    fputs(line, lf);
    fflush(lf);
    size += (unsigned long)n;
}

unsigned long alog_dropped(void) { return dropped; }

const char *alog_mask_ipv4(const char *ip, char *out, size_t c)
{
    const char *last = strrchr(ip, '.');
    int dots = 0;
    for (const char *p = ip; *p; p++) {
        if (*p == '.') dots++;
        else if (*p < '0' || *p > '9') { dots = -100; break; }
    }
    if (dots != 3 || !last || !last[1]) snprintf(out, c, "x");
    else snprintf(out, c, "x.x.x.%s", last + 1);
    return out;
}
