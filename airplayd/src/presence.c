/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Wired iPhone, factory receiver and hotspot address checks, see presence.h. */
#include "presence.h"
#include "ap_net.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <ctype.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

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
    return hit;
}

int presence_wired(const ap_conf *c)
{
    DIR *d;
    struct dirent *e;
    int hit = 0;
    if (c->wired_ipod_dev[0] && access(c->wired_ipod_dev, F_OK) == 0)
        return PRESENCE_DEV;
    if (c->wired_fs_dir[0] && (d = opendir(c->wired_fs_dir)) != NULL) {
        while (!hit && (e = readdir(d)) != NULL)
            hit = !strncmp(e->d_name, "ipod-", 5);
        closedir(d);
        if (hit)
            return PRESENCE_FS;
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
            return PRESENCE_PPS;
    }
    return PRESENCE_NONE;
}

const char *presence_kind(int kind)
{
    switch (kind) {
    case PRESENCE_DEV: return "wired iPhone: device node";
    case PRESENCE_FS: return "wired iPhone: /fs entry";
    case PRESENCE_PPS: return "wired iPhone: PPS device object";
    case PRESENCE_PORT: return "another receiver listens on the control port";
    default: return "none";
    }
}

/* 1 when something accepts a TCP connection on a:port within PRESENCE_PROBE_TIMEOUT_MS; nothing is bound (the kernel picks an
   ephemeral source port), the connection is closed at once */
static int connect_busy(struct in_addr a, unsigned port)
{
    struct sockaddr_in sa;
    struct pollfd pf;
    int fd = socket(AF_INET, SOCK_STREAM, 0), busy = 0, fl, err = 0;
    socklen_t el = sizeof err;
    if (fd < 0)
        return 0;
    fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, (fl < 0 ? 0 : fl) | O_NONBLOCK);
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = (in_port_t)htons((uint16_t)port);
    sa.sin_addr = a;
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) == 0)
        busy = 1;
    else if (errno == EINPROGRESS) {
        pf.fd = fd;
        pf.events = POLLOUT;
        pf.revents = 0;
        if (poll(&pf, 1, PRESENCE_PROBE_TIMEOUT_MS) == 1 && getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == 0)
            busy = 1;
    }
    close(fd);
    return busy;
}

int presence_port_busy(unsigned port, const char *skip_addr)
{
    struct ifaddrs *list, *i;
    struct in_addr lo, skip;
    int busy = 0;
    lo.s_addr = htonl(INADDR_LOOPBACK);
    skip.s_addr = 0;
    if (skip_addr && *skip_addr)
        inet_pton(AF_INET, skip_addr, &skip);
    if (lo.s_addr != skip.s_addr && connect_busy(lo, port))
        return 1;
    if (getifaddrs(&list) != 0)
        return 0;
    for (i = list; i && !busy; i = i->ifa_next) {
        struct in_addr a;
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_UP))
            continue;
        a = ((const struct sockaddr_in *)(const void *)i->ifa_addr)->sin_addr;
        if (a.s_addr == skip.s_addr || a.s_addr == lo.s_addr || a.s_addr == htonl(INADDR_ANY))
            continue;
        busy = connect_busy(a, port);
    }
    freeifaddrs(list);
    return busy;
}

int presence_if_addr(const char *ifname, char out[40])
{
    struct ifaddrs *list, *i;
    int r = -1;
    if (!ifname || !*ifname || getifaddrs(&list) != 0)
        return -1;
    for (i = list; i; i = i->ifa_next) {
        const struct sockaddr_in *sin;
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || strcmp(i->ifa_name, ifname) || !(i->ifa_flags & IFF_UP))
            continue;
        sin = (const struct sockaddr_in *)(const void *)i->ifa_addr;
        if (sin->sin_addr.s_addr == htonl(INADDR_ANY) || !inet_ntop(AF_INET, &sin->sin_addr, out, 40))
            continue;
        r = 0;
        break;
    }
    freeifaddrs(list);
    return r;
}

int presence_write_state(const char *path, const char *state, const char *addr, unsigned port)
{
    char tmp[AP_PATH_MAX + 8], buf[256];
    int fd, n, ok;
    if (!path || !*path)
        return 0;
    if (snprintf(tmp, sizeof tmp, "%s.new", path) >= (int)sizeof tmp)
        return -1;
    n = snprintf(buf, sizeof buf, "v=1\nstate=%s\npid=%ld\n%s%s%sport=%u\n", state, (long)getpid(), addr ? "addr=" : "",
                 addr ? addr : "", addr ? "\n" : "", port);
    if (n < 0 || n >= (int)sizeof buf)
        return -1;
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -1;
    ok = write(fd, buf, (size_t)n) == n;
    if (close(fd) != 0)
        ok = 0;
    if (!ok || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* ---- the checker thread (presence.h) ---- */
static pthread_mutex_t g_pw_mx = PTHREAD_MUTEX_INITIALIZER;
static const ap_conf *g_pw_conf;
static unsigned g_pw_port;
static int g_pw_probe;
static char g_pw_skip[40];
/* the skip address the last PRESENCE_PORT result was probed with (visit 5, car 2026-11-29: the receiver bound the hotspot
   address, the thread probed once more with the old skip "" before the main loop handed it the new one, found our own fresh
   listener and the receiver yielded to itself for another ~8 s) */
static char g_pw_kind_skip[40];
static int g_pw_kind;
static uint64_t g_pw_stamp, g_pw_t0;

static void *presence_thread(void *arg)
{
    uint64_t probe_ns = 0;
    int probe_busy = 0;
    char probe_skip[40] = "";
    sigset_t all;
    (void)arg;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL); /* signals stay with the main loop */
    for (;;) {
        char skip[40];
        struct timespec ts;
        uint64_t now = ap_now_ns();
        int kind;
        pthread_mutex_lock(&g_pw_mx);
        memcpy(skip, g_pw_skip, sizeof skip);
        pthread_mutex_unlock(&g_pw_mx);
        kind = presence_wired(g_pw_conf);
        if (!kind && g_pw_probe) { /* connect probe (no bind), at most every PRESENCE_PROBE_MS */
            /* a new skip address (the receiver bound or let go) probes at once: a result for the old one is not reused */
            if (!probe_ns || now - probe_ns >= (uint64_t)PRESENCE_PROBE_MS * 1000000ull || strcmp(skip, probe_skip)) {
                probe_ns = now ? now : 1;
                memcpy(probe_skip, skip, sizeof probe_skip);
                probe_busy = presence_port_busy(g_pw_port, skip);
            }
            if (probe_busy)
                kind = PRESENCE_PORT;
        }
        now = ap_now_ns();
        pthread_mutex_lock(&g_pw_mx);
        g_pw_kind = kind;
        memcpy(g_pw_kind_skip, probe_skip, sizeof g_pw_kind_skip);
        g_pw_stamp = now ? now : 1;
        pthread_mutex_unlock(&g_pw_mx);
        ts.tv_sec = PRESENCE_CHECK_MS / 1000;
        ts.tv_nsec = (long)(PRESENCE_CHECK_MS % 1000) * 1000000L;
        nanosleep(&ts, NULL);
    }
    return NULL;
}

int presence_start(const ap_conf *c, unsigned port, int probe)
{
    pthread_t t;
    pthread_attr_t a;
    int r;
    g_pw_conf = c;
    g_pw_port = port;
    g_pw_probe = probe;
    g_pw_t0 = ap_now_ns();
    if (pthread_attr_init(&a) != 0)
        return -1;
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    r = pthread_create(&t, &a, presence_thread, NULL);
    pthread_attr_destroy(&a);
    return r == 0 ? 0 : -1;
}

int presence_get(const char *skip, uint64_t now_ns, uint64_t *age_ns)
{
    int kind;
    uint64_t stamp, lim = (uint64_t)PRESENCE_STALE_MS * 1000000ull;
    pthread_mutex_lock(&g_pw_mx);
    snprintf(g_pw_skip, sizeof g_pw_skip, "%s", skip ? skip : "");
    kind = g_pw_kind;
    stamp = g_pw_stamp;
    if (kind == PRESENCE_PORT && strcmp(g_pw_kind_skip, g_pw_skip))
        kind = PRESENCE_WAIT; /* probed with another skip address (perhaps our own new listener): wait for the next round */
    pthread_mutex_unlock(&g_pw_mx);
    if (!stamp) {
        if (age_ns)
            *age_ns = now_ns > g_pw_t0 ? now_ns - g_pw_t0 : 0;
        return now_ns - g_pw_t0 < lim || now_ns < g_pw_t0 ? PRESENCE_WAIT : PRESENCE_STALE;
    }
    if (age_ns)
        *age_ns = now_ns > stamp ? now_ns - stamp : 0;
    if (now_ns > stamp && now_ns - stamp > lim)
        return PRESENCE_STALE;
    return kind;
}

/* ---- phone-gone (presence.h) ---- */
static int mac_norm(const char *in, char out[18])
{
    int i;
    for (i = 0; i < 17; i++) {
        char ch = in[i];
        if (i % 3 == 2 ? ch != ':' : !isxdigit((unsigned char)ch))
            return -1;
        out[i] = (char)tolower((unsigned char)ch);
    }
    out[17] = 0;
    return 0;
}

void presence_gone_mac(const char *file, char out[24])
{
    const char *p = file;
    out[0] = 0;
    while (p && *p) {
        if (!strncmp(p, "mac=", 4)) {
            const char *v = p + 4;
            size_t len = strcspn(v, "\r\n");
            if (len == 17 && mac_norm(v, out) != 0)
                out[0] = 0;
            return;
        }
        p = strchr(p, '\n');
        if (p)
            p++;
    }
}

int presence_gone_match(const char *gone_mac, const char *session_mac)
{
    char a[18], b[18];
    int r;
    if (!gone_mac || !gone_mac[0] || !session_mac || !session_mac[0])
        return 1;
    if (strlen(gone_mac) != 17 || strlen(session_mac) != 17 || mac_norm(gone_mac, a) || mac_norm(session_mac, b))
        return 1;
    r = !strcmp(a, b);
    memset(a, 0, sizeof a);
    memset(b, 0, sizeof b);
    return r;
}
