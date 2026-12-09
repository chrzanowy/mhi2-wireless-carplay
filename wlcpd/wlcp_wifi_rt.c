/* SPDX-License-Identifier: GPL-3.0-or-later
 * Runtime Wi-Fi credentials from uaputl. See wlcp_wifi_rt.h. */
#include "wlcp_wifi_rt.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "wlcp_log.h"

#define OUT_CAP 4096

static void setwhy(char *why, size_t cap, const char *what, const char *arg)
{
    if (why && cap)
        snprintf(why, cap, "%s: %s", arg, what);
}

/* 64-bit milliseconds: a 32-bit long overflows after 24.8 days of uptime */
static uint64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

static void nap(long ms)
{
    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = (suseconds_t)(ms * 1000L);
    select(0, NULL, NULL, NULL, &tv);
}

/* Children that did not die after SIGKILL within REAP_WAIT_MS are abandoned (a process stuck in a driver call can ignore even
 * SIGKILL for a while); they are collected with WNOHANG at the start of every later call. While one is alive no new uaputl is
 * started (see wlcp_wifi_rt.h), so the table holds at most one in practice; it is never trimmed silently. */
#define REAP_WAIT_MS 500
#define ABANDONED_MAX 8
static pid_t g_abandoned[ABANDONED_MAX];
static unsigned g_n_abandoned, g_ab_total, g_ab_untracked;
static int g_busy_logged;
static int (*g_kill)(pid_t, int) = kill;

void wlcp_wifi_rt_set_kill_fn(int (*fn)(pid_t, int)) { g_kill = fn ? fn : kill; }
unsigned wlcp_wifi_rt_abandoned_total(void) { return g_ab_total; }
unsigned wlcp_wifi_rt_abandoned_untracked(void) { return g_ab_untracked; }

unsigned wlcp_wifi_rt_reap_abandoned(void)
{
    unsigned i = 0;
    while (i < g_n_abandoned) {
        int st;
        pid_t w = waitpid(g_abandoned[i], &st, WNOHANG);
        if (w == g_abandoned[i] || (w < 0 && errno != EINTR)) {
            g_abandoned[i] = g_abandoned[--g_n_abandoned];
            wlcp_log(WL_INFO, "uaputl: an abandoned child was collected (%u still waiting)", g_n_abandoned);
        } else
            i++;
    }
    if (!g_n_abandoned && g_busy_logged) {
        g_busy_logged = 0;
        wlcp_log(WL_INFO, "%s", "uaputl: no stuck child left, uaputl runs again");
    }
    return g_n_abandoned;
}

int wlcp_wifi_rt_busy(void) { return wlcp_wifi_rt_reap_abandoned() != 0; }

/* SIGKILL, then wait at most REAP_WAIT_MS (polling). A child that still does not go is abandoned with one log line. */
static void reap(pid_t pid)
{
    int st;
    uint64_t end = now_ms() + REAP_WAIT_MS;
    g_kill(pid, SIGKILL);
    for (;;) {
        pid_t w = waitpid(pid, &st, WNOHANG);
        if (w == pid || (w < 0 && errno != EINTR))
            return;
        if (now_ms() >= end)
            break;
        nap(5);
    }
    g_ab_total++;
    if (g_n_abandoned >= ABANDONED_MAX) { /* cannot happen with the busy rule; kept visible if it ever does */
        g_ab_untracked++;
        wlcp_log(WL_ERROR, "uaputl: child did not exit %u ms after SIGKILL and the table is full: %u children cannot be collected "
                           "(%u abandoned since start)",
                 REAP_WAIT_MS, g_ab_untracked, g_ab_total);
        return;
    }
    g_abandoned[g_n_abandoned++] = pid;
    wlcp_log(WL_WARN, "uaputl: child did not exit %u ms after SIGKILL, abandoned (%u waiting to be collected, %u since start); "
                      "no new uaputl until it is gone",
             REAP_WAIT_MS, g_n_abandoned, g_ab_total);
}

/* the loop round (see wlcp_wifi_rt.h) */
static struct {
    int on, started, bg_used, deferred;
    uint64_t end;
} g_round;

void wlcp_wifi_rt_round_begin(void)
{
    g_round.on = 1;
    g_round.started = 0;
    g_round.bg_used = 0;
}
void wlcp_wifi_rt_round_end(void) { memset(&g_round, 0, sizeof g_round); }
int wlcp_wifi_rt_bg_claim(void)
{
    if (!g_round.on)
        return 1;
    if (g_round.bg_used)
        return 0;
    g_round.bg_used = 1;
    return 1;
}
int wlcp_wifi_rt_deferred(void) { return g_round.deferred; }

/* One overall time limit per request (a request = one public call below, which runs up to four uaputl commands): the first call
 * of the request starts the clock, later calls get what is left. Nested public calls share the clock of the outer one. */
static struct {
    int depth, defer;
    uint64_t end;
} g_req;
#define ROUND_MIN_MS 100 /* a request is not started with less than this left of the round's budget */

static void req_begin(const wlcp_conf *c)
{
    if (g_req.depth++ == 0) {
        uint64_t t = now_ms();
        g_req.end = t + c->uaputl_timeout_ms;
        g_req.defer = 0;
        g_round.deferred = 0;
        if (g_round.on) { /* the round's shared budget: the first request of the round starts its clock */
            if (!g_round.started) {
                g_round.started = 1;
                g_round.end = t + c->uaputl_timeout_ms;
            } else if (t + ROUND_MIN_MS > g_round.end)
                g_req.defer = 1;
            if (g_round.end < g_req.end)
                g_req.end = g_round.end;
        }
    }
}
static void req_end(void) { g_req.depth--; }

/* Run `path arg`, collect stdout (NUL terminated, at most OUT_CAP - 1 bytes). 0 or -1 with why. stderr goes to /dev/null. */
static int run_one(const char *path, const char *arg, unsigned timeout_ms, char *buf, size_t *len, char *why, size_t whycap)
{
    int pfd[2];
    pid_t pid;
    uint64_t deadline;
    size_t n = 0;
    int eof = 0, st = 0, done = 0;
    char *argv[3];

    *len = 0;
    buf[0] = 0;
    if (wlcp_wifi_rt_reap_abandoned()) { /* an earlier child is stuck in the driver: do not pile up more */
        if (!g_busy_logged) {
            g_busy_logged = 1;
            wlcp_log(WL_WARN, "%s", "uaputl: an abandoned child is still alive, uaputl requests are refused until it is gone");
        }
        setwhy(why, whycap, "busy", arg);
        return -1;
    }
    if (g_req.depth > 0 && g_req.defer) { /* the round's uaputl time is used up: nothing is run, the caller tries next round */
        g_round.deferred = 1;
        setwhy(why, whycap, "deferred", arg);
        return -1;
    }
    if (g_req.depth > 0)
        deadline = g_req.end;
    else
        deadline = now_ms() + timeout_ms;
    if (now_ms() >= deadline) { /* nothing left of the request's (or the round's) time */
        setwhy(why, whycap, "timeout", arg);
        return -1;
    }
    if (pipe(pfd) < 0) {
        setwhy(why, whycap, "pipe failed", arg);
        return -1;
    }
    pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        setwhy(why, whycap, "fork failed", arg);
        return -1;
    }
    if (pid == 0) {
        int nul = open("/dev/null", O_WRONLY);
        argv[0] = (char *)path;
        argv[1] = (char *)arg;
        argv[2] = NULL;
        dup2(pfd[1], 1);
        if (nul >= 0)
            dup2(nul, 2);
        close(pfd[0]);
        close(pfd[1]);
        if (nul > 2)
            close(nul);
        { /* the child must not hold the bridge or listening sockets or the log file of the daemon */
            int fd;
            for (fd = 3; fd < 256; fd++)
                close(fd);
        }
        execv(path, argv);
        _exit(127);
    }
    close(pfd[1]);
    while (!eof) {
        fd_set rs;
        struct timeval tv;
        uint64_t t = now_ms();
        long left = t >= deadline ? 0 : (long)(deadline - t);
        int r;
        if (left <= 0)
            goto timed_out;
        FD_ZERO(&rs);
        FD_SET(pfd[0], &rs);
        tv.tv_sec = (time_t)(left / 1000);
        tv.tv_usec = (suseconds_t)((left % 1000) * 1000);
        r = select(pfd[0] + 1, &rs, NULL, NULL, &tv);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            close(pfd[0]);
            reap(pid);
            setwhy(why, whycap, "select failed", arg);
            return -1;
        }
        if (r == 0)
            goto timed_out;
        {
            ssize_t k = read(pfd[0], buf + n, OUT_CAP - n);
            if (k < 0) {
                if (errno == EINTR)
                    continue;
                close(pfd[0]);
                reap(pid);
                setwhy(why, whycap, "read failed", arg);
                return -1;
            }
            if (k == 0) {
                eof = 1;
                break;
            }
            n += (size_t)k;
            if (n >= OUT_CAP) { /* buffer full: no room for the terminator, refuse */
                close(pfd[0]);
                reap(pid);
                memset(buf, 0, OUT_CAP);
                setwhy(why, whycap, "output too long", arg);
                return -1;
            }
        }
    }
    close(pfd[0]);
    /* output closed: the child should exit now, give it the rest of the time */
    while (!done) {
        pid_t w = waitpid(pid, &st, WNOHANG);
        if (w == pid)
            done = 1;
        else if (w < 0 && errno != EINTR) {
            memset(buf, 0, OUT_CAP);
            setwhy(why, whycap, "wait failed", arg);
            return -1;
        } else if (now_ms() >= deadline) {
            reap(pid);
            memset(buf, 0, OUT_CAP);
            setwhy(why, whycap, "timeout", arg);
            return -1;
        } else
            nap(5);
    }
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        memset(buf, 0, OUT_CAP);
        setwhy(why, whycap, WIFEXITED(st) && WEXITSTATUS(st) == 127 ? "cannot run uaputl" : "non-zero exit", arg);
        return -1;
    }
    buf[n] = 0;
    *len = n;
    return 0;
timed_out:
    close(pfd[0]);
    reap(pid);
    memset(buf, 0, OUT_CAP);
    setwhy(why, whycap, "timeout", arg);
    return -1;
}

static size_t trim_right(char *s, size_t n, const char *set)
{
    while (n && strchr(set, s[n - 1]))
        n--;
    s[n] = 0;
    return n;
}

/* Find the value of `label` in the text (lines split at \n, a trailing \r removed). The first line whose label (text before the
 * first " = ", blanks around it ignored) equals `label` wins; without such a line the single line containing " = " is taken,
 * but only when there is exactly one. Value = everything after the first " = ", the line end removed, nothing else trimmed.
 * Returns the value length (may be 0) with *val pointing into the (modified) text, or -1 with why. */
static long find_value(char *text, const char *label, char **val, char *why, size_t whycap, const char *arg)
{
    char *line = text, *only = NULL, *hit = NULL;
    unsigned seps = 0;
    size_t ll = strlen(label);
    while (ll && label[ll - 1] == ' ')
        ll--;
    while (*line) {
        char *nl = strchr(line, '\n'), *sep, *lb = line;
        size_t labn;
        if (nl)
            *nl = 0;
        sep = strstr(line, " = ");
        if (sep) {
            seps++;
            only = line;
            labn = (size_t)(sep - line);
            while (labn && line[labn - 1] == ' ')
                labn--;
            while (labn && *lb == ' ') {
                lb++;
                labn--;
            }
            if (!hit && labn == ll && !strncmp(lb, label, ll))
                hit = line;
        }
        line = nl ? nl + 1 : line + strlen(line);
    }
    if (!hit && seps == 1)
        hit = only;
    if (!hit) {
        setwhy(why, whycap, seps ? "label not found and more than one value line" : "no value line", arg);
        return -1;
    }
    {
        char *v = strstr(hit, " = ") + 3;
        size_t n = strlen(v);
        while (n && v[n - 1] == '\r')
            v[--n] = 0;
        *val = v;
        return (long)n;
    }
}

static int map_protocol(const char *v, uint8_t *sec)
{
    static const struct { const char *n; uint8_t s; } m[] = {
        {"WPA2", IAP2_SEC_WPA2},  {"WPA", IAP2_SEC_WPA},   {"OPEN", IAP2_SEC_NONE}, {"NONE", IAP2_SEC_NONE},
        {"WPA3", IAP2_SEC_WPA3}, {"WPA3T", IAP2_SEC_WPA3_TRANSITION}, {"WPA3_TRANSITION", IAP2_SEC_WPA3_TRANSITION},
        {"WPA2_WPA3", IAP2_SEC_WPA3_TRANSITION}, {"WPA2/WPA3", IAP2_SEC_WPA3_TRANSITION}};
    unsigned i;
    for (i = 0; i < sizeof m / sizeof m[0]; i++)
        if (!strcmp(v, m[i].n)) {
            *sec = m[i].s;
            return 0;
        }
    return -1;
}

static int wlcp_wifi_rt_channel_impl(const wlcp_conf *c, unsigned *chan, char *why, size_t whycap)
{
    char buf[OUT_CAP], *v, *end;
    size_t len;
    long n;
    unsigned long ch;
    if (why && whycap)
        why[0] = 0;
    if (run_one(c->uaputl_path, "sys_cfg_channel", c->uaputl_timeout_ms, buf, &len, why, whycap))
        return -1;
    n = find_value(buf, "Channel", &v, why, whycap, "sys_cfg_channel");
    if (n < 0)
        return -1;
    n = (long)trim_right(v, (size_t)n, " \t");
    ch = strtoul(v, &end, 10);
    if (!n || *end || ch < 1 || ch > 196) {
        setwhy(why, whycap, "bad channel", "sys_cfg_channel");
        return -1;
    }
    *chan = (unsigned)ch;
    return 0;
}

static int sta_hex(char ch)
{
    if (ch >= '0' && ch <= '9')
        return ch - '0';
    if (ch >= 'a' && ch <= 'f')
        return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F')
        return ch - 'A' + 10;
    return -1;
}

/* "MAC Address: 02:5a:..": 0 with mac, -1 when the line is not exactly that */
static int sta_mac_line(const char *p, uint8_t mac[6])
{
    int b;
    if (strncmp(p, "MAC Address", 11))
        return -1;
    p += 11;
    while (*p == ' ' || *p == '\t')
        p++;
    if (*p++ != ':')
        return -1;
    while (*p == ' ' || *p == '\t')
        p++;
    for (b = 0; b < 6; b++) {
        int h = sta_hex(p[0]), l = h < 0 ? -1 : sta_hex(p[1]);
        if (h < 0 || l < 0)
            return -1;
        mac[b] = (uint8_t)(h << 4 | l);
        p += 2;
        if (b < 5 && *p++ != ':')
            return -1;
    }
    while (*p == ' ' || *p == '\t' || *p == '\r')
        p++;
    return *p ? -1 : 0;
}

static int wlcp_wifi_rt_stations_impl(const wlcp_conf *c, unsigned *n, uint8_t (*macs)[6], unsigned cap, unsigned *nmac, char *why,
                                      size_t whycap)
{
    char buf[OUT_CAP], *line;
    size_t len;
    int rc = -1, counted = 0;
    if (why && whycap)
        why[0] = 0;
    if (nmac)
        *nmac = 0;
    if (run_one(c->uaputl_path, "sta_list", c->uaputl_timeout_ms, buf, &len, why, whycap))
        return -1;
    /* the line "Number of STA = N"; with macs, also the "MAC Address:" lines after it (kept in memory only, never logged); the
       other parts of the station blocks (signal, power state) are skipped unread */
    line = buf;
    while (*line) {
        char *nl = strchr(line, '\n'), *p = line;
        if (nl)
            *nl = 0;
        while (*p == ' ' || *p == '\t')
            p++;
        if (!strncmp(p, "Number of STA", 13)) {
            p += 13;
            while (*p == ' ' || *p == '\t')
                p++;
            if (*p == '=') {
                p++;
                while (*p == ' ' || *p == '\t')
                    p++;
                if (*p >= '0' && *p <= '9') {
                    char *end;
                    unsigned long v = strtoul(p, &end, 10);
                    while (*end == ' ' || *end == '\t' || *end == '\r')
                        end++;
                    if (!*end && v <= 1000) {
                        *n = (unsigned)v;
                        rc = 0;
                    }
                }
            }
            if (rc || !macs)
                break;
            counted = 1;
        } else if (counted && nmac && *nmac < cap) {
            uint8_t m[6];
            if (!sta_mac_line(p, m)) {
                memcpy(macs[*nmac], m, 6);
                (*nmac)++;
            }
        }
        if (!nl)
            break;
        line = nl + 1;
    }
    if (rc) {
        setwhy(why, whycap, "no station count", "sta_list");
        if (nmac)
            *nmac = 0;
    }
    memset(buf, 0, sizeof buf);
    return rc;
}

int wlcp_if_ipv4(const char *ifname, char *buf, size_t cap)
{
    struct ifaddrs *list, *i;
    int r = 0;
    if (buf && cap)
        buf[0] = 0;
    if (getifaddrs(&list) != 0)
        return -1;
    for (i = list; i; i = i->ifa_next)
        if (i->ifa_name && !strcmp(i->ifa_name, ifname) && i->ifa_addr && i->ifa_addr->sa_family == AF_INET) {
            r = 1;
            if (buf && cap) {
                const struct sockaddr_in *sin = (const struct sockaddr_in *)(const void *)i->ifa_addr;
                if (!inet_ntop(AF_INET, &sin->sin_addr, buf, (socklen_t)cap)) {
                    buf[0] = 0;
                    r = -1;
                }
            }
            break;
        }
    freeifaddrs(list);
    return r;
}

int wlcp_if_has_ipv4(const char *ifname) { return wlcp_if_ipv4(ifname, NULL, 0); }

int wlcp_read_hex_key(const char *path, char *out, size_t cap, char *why, size_t whycap)
{
    char raw[512];
    size_t n, k = 0, i;
    int fd = open(path, O_RDONLY);
    ssize_t r;
    if (cap)
        out[0] = 0;
    if (fd < 0) {
        setwhy(why, whycap, "cannot open", "public key file");
        return -1;
    }
    r = read(fd, raw, sizeof raw);
    close(fd);
    if (r < 0) {
        setwhy(why, whycap, "cannot read", "public key file");
        return -1;
    }
    n = (size_t)r;
    for (i = 0; i < n; i++) {
        char ch = raw[i];
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n')
            continue;
        if (!isxdigit((unsigned char)ch) || k + 1 >= cap || k >= WLCP_PK_HEX_LEN) {
            memset(raw, 0, sizeof raw);
            out[0] = 0;
            setwhy(why, whycap, isxdigit((unsigned char)ch) ? "longer than 64 hex digits" : "not hex", "public key file");
            return -1;
        }
        out[k++] = ch;
    }
    memset(raw, 0, sizeof raw);
    out[k] = 0;
    if (k != WLCP_PK_HEX_LEN) {
        out[0] = 0;
        setwhy(why, whycap, n == sizeof raw ? "file too long" : "not 64 hex digits", "public key file");
        return -1;
    }
    wlcp_log_add_secret(out);
    return 0;
}

/* a PPS object (a small text file) containing the Apple vendor id */
static int pps_has_apple(const char *path)
{
    char buf[4096];
    int fd = open(path, O_RDONLY | O_NONBLOCK), hit = 0;
    ssize_t r;
    if (fd < 0)
        return 0;
    r = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (r > 0) {
        buf[r] = 0;
        hit = strstr(buf, "vendor_id::0x05ac") != NULL;
    }
    memset(buf, 0, sizeof buf);
    return hit;
}

int wlcp_wired_present(const wlcp_conf *c)
{
    DIR *d;
    struct dirent *e;
    int hit = 0;
    if (c->wired_ipod_dev[0] && access(c->wired_ipod_dev, F_OK) == 0)
        return WLCP_WIRED_DEV;
    if (c->wired_fs_dir[0] && (d = opendir(c->wired_fs_dir)) != NULL) {
        while (!hit && (e = readdir(d)) != NULL)
            hit = !strncmp(e->d_name, "ipod-", 5);
        closedir(d);
        if (hit)
            return WLCP_WIRED_FS;
    }
    if (c->wired_pps_dir[0] && (d = opendir(c->wired_pps_dir)) != NULL) {
        char p[512];
        while (!hit && (e = readdir(d)) != NULL) {
            struct stat st;
            if (e->d_name[0] == '.')
                continue;
            if (snprintf(p, sizeof p, "%s/%s", c->wired_pps_dir, e->d_name) >= (int)sizeof p)
                continue;
            if (stat(p, &st) == 0 && S_ISREG(st.st_mode))
                hit = pps_has_apple(p);
        }
        closedir(d);
        if (hit)
            return WLCP_WIRED_PPS;
    }
    return WLCP_WIRED_NONE;
}

const char *wlcp_wired_kind(int kind)
{
    switch (kind) {
    case WLCP_WIRED_DEV: return "device node";
    case WLCP_WIRED_FS: return "/fs entry";
    case WLCP_WIRED_PPS: return "PPS device object";
    default: return "none";
    }
}

static int wlcp_wifi_rt_ssid_impl(const wlcp_conf *c, char *ssid, size_t cap, char *why, size_t whycap)
{
    char buf[OUT_CAP], *v;
    size_t len;
    long n;
    int rc = -1;
    if (why && whycap)
        why[0] = 0;
    if (cap)
        ssid[0] = 0;
    if (run_one(c->uaputl_path, "sys_cfg_ssid", c->uaputl_timeout_ms, buf, &len, why, whycap))
        return -1;
    n = find_value(buf, c->uaputl_ssid_label, &v, why, whycap, "sys_cfg_ssid");
    if (n < 0)
        goto out;
    if (n < 1 || n > 32 || (size_t)n >= cap) {
        setwhy(why, whycap, n ? "ssid longer than 32" : "ssid empty", "sys_cfg_ssid");
        goto out;
    }
    memcpy(ssid, v, (size_t)n);
    ssid[n] = 0;
    wlcp_log_set_secret(WLCP_SECRET_SSID, ssid);
    rc = 0;
out:
    memset(buf, 0, sizeof buf);
    return rc;
}

static int all_hex(const char *v, int n)
{
    int i;
    for (i = 0; i < n; i++)
        if (!((v[i] >= '0' && v[i] <= '9') || (v[i] >= 'a' && v[i] <= 'f') || (v[i] >= 'A' && v[i] <= 'F')))
            return 0;
    return 1;
}

static int wlcp_wifi_rt_read_impl(const wlcp_conf *c, iap2_wifi_cfg *out, char *why, size_t whycap)
{
    char buf[OUT_CAP], *v;
    size_t len;
    long n;
    int rc = -1;

    memset(out, 0, sizeof *out);
    if (why && whycap)
        why[0] = 0;

    /* security first: it decides whether the passphrase is read and checked */
    if (run_one(c->uaputl_path, "sys_cfg_protocol", c->uaputl_timeout_ms, buf, &len, why, whycap))
        goto out;
    n = find_value(buf, "PROTOCOL", &v, why, whycap, "sys_cfg_protocol");
    if (n < 0)
        goto out;
    n = (long)trim_right(v, (size_t)n, " \t");
    if (map_protocol(v, &out->security)) {
        setwhy(why, whycap, "unsupported protocol", "sys_cfg_protocol");
        goto out;
    }

    {
        unsigned cv;
        if (wlcp_wifi_rt_channel(c, &cv, why, whycap))
            goto out;
        out->channel = (uint8_t)cv;
    }

    if (wlcp_wifi_rt_ssid(c, out->ssid, sizeof out->ssid, why, whycap))
        goto out;

    if (out->security != IAP2_SEC_NONE) {
        if (run_one(c->uaputl_path, "sys_cfg_wpa_passphrase", c->uaputl_timeout_ms, buf, &len, why, whycap))
            goto out;
        n = find_value(buf, c->uaputl_pass_label, &v, why, whycap, "sys_cfg_wpa_passphrase");
        if (n < 0)
            goto out;
        /* 8..63 characters, or 64 hex digits: the unit's uaputl reports the raw PSK (what the hotspot menu sets is not visible);
           the iPhone takes the 64 hex digits as the WPA2 key */
        if ((n < 8 || n > 63) && !(n == 64 && all_hex(v, 64))) {
            setwhy(why, whycap, "passphrase is not 8..63 characters nor 64 hex digits", "sys_cfg_wpa_passphrase");
            goto out;
        }
        memcpy(out->passphrase, v, (size_t)n);
        wlcp_log_set_secret(WLCP_SECRET_PASS, out->passphrase);
    }
    out->has_bssid = c->has_wifi_bssid;
    memcpy(out->bssid, c->wifi_bssid, 6);
    rc = 0;
out:
    memset(buf, 0, sizeof buf);
    if (rc)
        memset(out, 0, sizeof *out);
    return rc;
}

int wlcp_wifi_rt_channel(const wlcp_conf *c, unsigned *chan, char *why, size_t whycap)
{
    int r;
    req_begin(c);
    r = wlcp_wifi_rt_channel_impl(c, chan, why, whycap);
    req_end();
    return r;
}

int wlcp_wifi_rt_stations(const wlcp_conf *c, unsigned *n, char *why, size_t whycap)
{
    int r;
    req_begin(c);
    r = wlcp_wifi_rt_stations_impl(c, n, NULL, 0, NULL, why, whycap);
    req_end();
    return r;
}

int wlcp_wifi_rt_station_macs(const wlcp_conf *c, unsigned *n, uint8_t (*macs)[6], unsigned cap, unsigned *nmac, char *why,
                              size_t whycap)
{
    int r;
    req_begin(c);
    r = wlcp_wifi_rt_stations_impl(c, n, macs, cap, nmac, why, whycap);
    req_end();
    return r;
}

int wlcp_wifi_rt_ssid(const wlcp_conf *c, char *ssid, size_t cap, char *why, size_t whycap)
{
    int r;
    req_begin(c);
    r = wlcp_wifi_rt_ssid_impl(c, ssid, cap, why, whycap);
    req_end();
    return r;
}

int wlcp_wifi_rt_read(const wlcp_conf *c, iap2_wifi_cfg *out, char *why, size_t whycap)
{
    int r;
    req_begin(c);
    r = wlcp_wifi_rt_read_impl(c, out, why, whycap);
    req_end();
    return r;
}
