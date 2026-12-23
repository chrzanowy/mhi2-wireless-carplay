/* SPDX-License-Identifier: GPL-3.0-or-later */
/* AID map scale: see aidscale.h and IPC.md "AID map scale". */
#include "aidscale.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define AIDSCALE_FILE_MAX 64
#define AIDSCALE_SHOW_MAX 16

unsigned aidscale_parse(const char *buf, size_t n)
{
    while (n && (buf[n - 1] == '\r' || buf[n - 1] == '\n' || buf[n - 1] == ' ' || buf[n - 1] == '\t'))
        n--;
    if (n == 3 && !memcmp(buf, "100", 3))
        return 100;
    if (n == 2 && !memcmp(buf, "90", 2))
        return 90;
    if (n == 2 && !memcmp(buf, "80", 2))
        return 80;
    return 0;
}

unsigned aidscale_mm(unsigned base, unsigned percent)
{
    if (!percent)
        return base;
    return (unsigned)(((unsigned long long)base * 100u + percent / 2u) / percent);
}

/* what was found, for the log: printable ASCII (other bytes as '?'), at most AIDSCALE_SHOW_MAX characters ("..." when cut) */
static void show(const char *buf, size_t n, char *out, size_t cap)
{
    size_t i, k = 0;
    for (i = 0; i < n && i < AIDSCALE_SHOW_MAX && k + 1 < cap; i++)
        out[k++] = buf[i] >= 0x20 && buf[i] < 0x7f && buf[i] != '"' ? buf[i] : '?';
    out[k] = 0;
    if (n > AIDSCALE_SHOW_MAX && k + 3 < cap)
        strcpy(out + k, "...");
}

int aidscale_apply(ap_conf *c, char *msg, size_t cap)
{
    char buf[AIDSCALE_FILE_MAX + 1], why[AP_PATH_MAX + 96], seen[AIDSCALE_SHOW_MAX + 4];
    unsigned pct = 0;
    int fd, bad = 0;
    ssize_t r;
    size_t n = 0;
    struct stat sb;
    c->aid_scale_pct = 100;
    if (!c->aid_scale_path[0]) {
        snprintf(why, sizeof why, "100%% (aid_scale_path empty: off)");
    } else if ((fd = open(c->aid_scale_path, O_RDONLY | O_NONBLOCK)) < 0) {
        bad = errno != ENOENT;
        if (bad)
            snprintf(why, sizeof why, "100%% (%s unreadable, errno %d)", c->aid_scale_path, errno);
        else
            snprintf(why, sizeof why, "100%% (no file)");
    } else {
        if (fstat(fd, &sb) || !S_ISREG(sb.st_mode)) {
            bad = 1;
            snprintf(why, sizeof why, "100%% (%s is not a regular file)", c->aid_scale_path);
        } else {
            while (n < sizeof buf && (r = read(fd, buf + n, sizeof buf - n)) != 0) {
                if (r < 0) {
                    if (errno == EINTR)
                        continue;
                    bad = 1;
                    break;
                }
                n += (size_t)r;
            }
            if (bad)
                snprintf(why, sizeof why, "100%% (%s unreadable, errno %d)", c->aid_scale_path, errno);
            else if (n > AIDSCALE_FILE_MAX) {
                bad = 1;
                show(buf, n, seen, sizeof seen);
                snprintf(why, sizeof why, "100%% (%s holds \"%s\", more than %d bytes)", c->aid_scale_path, seen, AIDSCALE_FILE_MAX);
            } else if ((pct = aidscale_parse(buf, n)) == 0) {
                bad = 1;
                show(buf, n, seen, sizeof seen);
                snprintf(why, sizeof why, "100%% (%s holds \"%s\", not 100/90/80)", c->aid_scale_path, seen);
            } else
                snprintf(why, sizeof why, "%u%% from %s", pct, c->aid_scale_path);
        }
        close(fd);
    }
    if (pct) {
        c->aid_scale_pct = pct;
        c->alt.width_mm = aidscale_mm(c->alt.width_mm, pct);
        c->alt.height_mm = aidscale_mm(c->alt.height_mm, pct);
    }
    snprintf(msg, cap, "aid scale: %s -> alt %ux%u mm (%ux%u px)", why, c->alt.width_mm, c->alt.height_mm, c->alt.width, c->alt.height);
    return bad;
}
