/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "appfiles.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "hmi_ipc.h"
#include "wlcp_log.h"

static int write_file(const char *path, const char *data, size_t n, mode_t mode)
{
    char tmp[260];
    int fd, ok;
    if (!path[0] || snprintf(tmp, sizeof tmp, "%s.new", path) >= (int)sizeof tmp)
        return -1;
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0)
        return -1;
    ok = write(fd, data, n) == (ssize_t)n;
    if (close(fd) != 0)
        ok = 0;
    if (!ok || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* 1 read (NUL-terminated), 0 missing, -1 error or larger than cap - 1 */
static int read_file(const char *path, char *buf, size_t cap)
{
    ssize_t r;
    int fd;
    buf[0] = 0;
    if (!path[0])
        return 0;
    fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0)
        return errno == ENOENT ? 0 : -1;
    r = read(fd, buf, cap);
    close(fd);
    if (r < 0 || (size_t)r >= cap)
        return -1;
    buf[r] = 0;
    return 1;
}

void appf_pct(const char *in, char *out, size_t cap)
{
    static const char hx[] = "0123456789ABCDEF";
    size_t o = 0;
    if (!cap)
        return;
    if (!in || !in[0]) {
        snprintf(out, cap, "-");
        return;
    }
    for (; *in; in++) {
        unsigned char c = (unsigned char)*in;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '~' || c == '-') {
            if (o + 1 >= cap)
                break;
            out[o++] = (char)c;
        } else {
            if (o + 3 >= cap)
                break;
            out[o++] = '%';
            out[o++] = hx[c >> 4];
            out[o++] = hx[c & 15];
        }
    }
    out[o] = 0;
}

int appf_peer_seen_write(const char *path, const char *peer_hex, const char *bt, const char *name, uint64_t ts_ms)
{
    char buf[512], nm[200];
    int n;
    if (!path[0])
        return -1;
    appf_pct(name, nm, sizeof nm);
    n = snprintf(buf, sizeof buf, "v=1\npeer=%s\nbt=%s\nname=%s\nts_ms=%llu\n", peer_hex, bt && bt[0] ? bt : "-", nm,
                 (unsigned long long)ts_ms);
    if (n < 0 || (size_t)n >= sizeof buf)
        return -1;
    return write_file(path, buf, (size_t)n, 0600);
}

int appf_policy_read(const char *path, char allow[18])
{
    char buf[300], *line, *save = NULL;
    int r = read_file(path, buf, sizeof buf), v1 = 0, have = 0;
    allow[0] = 0;
    if (r <= 0)
        return r;
    for (line = strtok_r(buf, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
        if (!strcmp(line, "v=1"))
            v1 = 1;
        else if (!strncmp(line, "allow=", 6)) {
            if (!strcmp(line + 6, "all"))
                have = 0;
            else if (hmi_normalize_bt(line + 6, allow))
                return -1;
            else
                have = 1;
        }
    }
    if (!v1) {
        allow[0] = 0;
        return -1;
    }
    return have;
}

int appf_phones_bts(const char *path, const char *peer_hex, char out[][18], int max)
{
    char buf[4200], *line, *save = NULL;
    char bts[16][18], peers[16][132];
    int i, k = 0;
    if (read_file(path, buf, sizeof buf) != 1 || strncmp(buf, "v=1\n", 4))
        return 0;
    memset(bts, 0, sizeof bts);
    memset(peers, 0, sizeof peers);
    for (line = strtok_r(buf, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
        char *dot, *eq;
        long idx;
        if (line[0] != 'p' || !(dot = strchr(line, '.')) || !(eq = strchr(dot, '=')))
            continue;
        idx = strtol(line + 1, NULL, 10);
        if (idx < 0 || idx >= 16)
            continue;
        *eq = 0;
        if (!strcmp(dot + 1, "bt")) {
            if (hmi_normalize_bt(eq + 1, bts[idx]))
                bts[idx][0] = 0;
        } else if (!strcmp(dot + 1, "peer"))
            snprintf(peers[idx], sizeof peers[idx], "%s", eq + 1);
    }
    for (i = 0; i < 16 && k < max; i++)
        if (bts[i][0] && peers[i][0] && !strcmp(peers[i], peer_hex))
            memcpy(out[k++], bts[i], 18);
    return k;
}

int appf_phones_names(const char *path, const char *peer_hex)
{
    char buf[4200], *line, *save = NULL;
    if (!path || !path[0] || !peer_hex[0] || read_file(path, buf, sizeof buf) != 1 || strncmp(buf, "v=1\n", 4))
        return 0;
    for (line = strtok_r(buf, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
        char *dot, *eq;
        if (line[0] != 'p' || !(dot = strchr(line, '.')) || !(eq = strchr(dot, '=')))
            continue;
        *eq = 0;
        if (!strcmp(dot + 1, "peer") && !strcmp(eq + 1, peer_hex))
            return 1;
    }
    return 0;
}

int appf_phones_has_bt(const char *path, const char *bt)
{
    char buf[4200], *line, *save = NULL, want[18];
    if (!path || !path[0] || hmi_normalize_bt(bt, want) || read_file(path, buf, sizeof buf) != 1 || strncmp(buf, "v=1\n", 4))
        return 0;
    for (line = strtok_r(buf, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
        char *dot, *eq, c[1][18];
        if (line[0] != 'p' || !(dot = strchr(line, '.')) || !(eq = strchr(dot, '=')))
            continue;
        *eq = 0;
        if (!strcmp(dot + 1, "bt") && !hmi_normalize_bt(eq + 1, c[0]) && appf_policy_allows(want, c, 1))
            return 1;
    }
    return 0;
}

/* AA:BB:CC:DD:EE:FF -> FF:EE:DD:CC:BB:AA (the factory HMI may report the address the other way round) */
static void bt_reverse(const char *in, char out[18])
{
    int i;
    for (i = 0; i < 6; i++)
        memcpy(out + 3 * i, in + 3 * (5 - i), 2);
    for (i = 0; i < 5; i++)
        out[3 * i + 2] = ':';
    out[17] = 0;
}

int appf_policy_allows(const char *allow, char cand[][18], int n)
{
    char rev[18];
    int i;
    if (strlen(allow) != 17)
        return 0;
    bt_reverse(allow, rev);
    for (i = 0; i < n; i++)
        if (cand[i][0] && (!strcmp(cand[i], allow) || !strcmp(cand[i], rev)))
            return 1;
    return 0;
}

int appf_rate_ok(appf_rate *r, uint64_t now_ns, unsigned *suppressed)
{
    if (r->started && now_ns - r->last_ns < APPF_RATE_NS) {
        r->suppressed++;
        return 0;
    }
    *suppressed = r->suppressed;
    r->suppressed = 0;
    r->started = 1;
    r->last_ns = now_ns;
    return 1;
}

static char g_err_code[24];
static uint64_t g_err_ts;

void appf_err_set(const char *path, const char *code, const char *detail, uint64_t ts_ms)
{
    char buf[160];
    int n;
    if (!path[0] || (!strcmp(code, g_err_code) && ts_ms - g_err_ts < 1000u))
        return;
    n = snprintf(buf, sizeof buf, "v=1\ncode=%s\nts_ms=%llu\ndetail=%s\n", code, (unsigned long long)ts_ms, detail);
    if (n < 0 || (size_t)n >= sizeof buf || write_file(path, buf, (size_t)n, 0644)) {
        wlcp_log(WL_WARN, "error file for the settings app not written (errno %d)", errno);
        return;
    }
    snprintf(g_err_code, sizeof g_err_code, "%s", code);
    g_err_ts = ts_ms;
}

void appf_err_clear(const char *path)
{
    g_err_code[0] = 0;
    if (path[0])
        unlink(path);
}
