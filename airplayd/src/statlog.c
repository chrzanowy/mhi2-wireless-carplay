/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The media statistics log, see statlog.h. */
#include "statlog.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "wlcp_log.h"

void statlog_init(statlog *s, const char *path, unsigned cap_bytes, unsigned floor_kb)
{
    memset(s, 0, sizeof *s);
    snprintf(s->path, sizeof s->path, "%s", path ? path : "");
    s->cap = cap_bytes < 1024 ? 1024 : cap_bytes;
    s->floor_kb = floor_kb;
}

static void mkparent(const char *path)
{
    char d[AP_PATH_MAX];
    char *sl;
    snprintf(d, sizeof d, "%s", path);
    sl = strrchr(d, '/');
    if (!sl || sl == d)
        return;
    *sl = 0;
    mkdir(d, 0755); /* EEXIST and the rest: the open below tells */
}

/* 1 = the log directory has at least floor_kb free (made first when missing); 0 = less, or its free space cannot be read */
static int free_ok(const statlog *s)
{
    char d[AP_PATH_MAX];
    char *sl;
    struct statvfs sv;
    snprintf(d, sizeof d, "%s", s->path);
    sl = strrchr(d, '/');
    if (!sl)
        snprintf(d, sizeof d, ".");
    else if (sl == d)
        d[1] = 0;
    else
        *sl = 0;
    if (statvfs(d, &sv) != 0) {
        if (errno != ENOENT)
            return 0;
        mkparent(s->path);
        if (statvfs(d, &sv) != 0)
            return 0;
    }
    return (unsigned long long)sv.f_bavail * (unsigned long long)sv.f_frsize / 1024u >= s->floor_kb;
}

int statlog_write(statlog *s, uint64_t now_ms, const char *line)
{
    char buf[1024];
    struct stat sb;
    int n, fd, ok, full;
    if (!s->path[0])
        return -1;
    n = snprintf(buf, sizeof buf, "%llu %s\n", (unsigned long long)now_ms, line);
    if (n < 0)
        return -1;
    if ((size_t)n >= sizeof buf) { /* cut, still one line */
        n = (int)sizeof buf - 1;
        buf[n - 1] = '\n';
    }
    full = stat(s->path, &sb) == 0 && (unsigned long long)sb.st_size + (unsigned)n > s->cap;
    if (s->floor_kb && ((full && !s->nospace) || s->since_check == 0)) /* below the floor: only the periodic check */
        s->nospace = !free_ok(s);
    if (s->floor_kb && ++s->since_check >= STATLOG_FLOOR_EVERY)
        s->since_check = 0;
    if (s->nospace) {
        s->failures++;
        if (!s->failed_logged)
            wlcp_log(WL_WARN, "stats log not written: less than %u KB free in its directory; checked again every %u lines",
                     s->floor_kb, STATLOG_FLOOR_EVERY);
        s->failed_logged = 1;
        return -1;
    }
    if (full) {
        char old[AP_PATH_MAX + 4];
        snprintf(old, sizeof old, "%s.1", s->path);
        if (rename(s->path, old) == 0)
            s->rotations++;
        else
            unlink(s->path); /* never past the cap */
    }
    fd = open(s->path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0 && errno == ENOENT) {
        mkparent(s->path);
        fd = open(s->path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    }
    ok = fd >= 0 && write(fd, buf, (size_t)n) == n;
    if (fd >= 0 && close(fd) != 0)
        ok = 0;
    if (!ok) {
        s->failures++;
        if (!s->failed_logged)
            wlcp_log(WL_WARN, "stats log not written (errno %d); tried again at every line", errno);
        s->failed_logged = 1;
        return -1;
    }
    s->failed_logged = 0;
    s->lines++;
    return 0;
}
