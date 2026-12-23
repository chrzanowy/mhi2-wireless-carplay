/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Wired iPhone and hotspot address checks, see presence.h. */
#include "presence.h"
#include "ap_net.h"
#include "wl_clock.h"
#include "wl_file.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <ctype.h>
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
    default: return "none";
    }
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
    char buf[256];
    int n;
    if (!path || !*path)
        return 0;
    n = snprintf(buf, sizeof buf, "v=1\nstate=%s\npid=%ld\n%s%s%sport=%u\n", state, (long)getpid(), addr ? "addr=" : "",
                 addr ? addr : "", addr ? "\n" : "", port);
    if (n < 0 || n >= (int)sizeof buf)
        return -1;
    return wl_file_replace(path, buf, (size_t)n, 0644, WL_FILE_NOSYNC);
}

/* ---- the checker thread (presence.h) ---- */
static pthread_mutex_t g_pw_mx = PTHREAD_MUTEX_INITIALIZER;
static const ap_conf *g_pw_conf;
static int g_pw_kind;
static uint64_t g_pw_stamp, g_pw_t0;

static void *presence_thread(void *arg)
{
    sigset_t all;
    (void)arg;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL); /* signals stay with the main loop */
    for (;;) {
        struct timespec ts;
        int kind = presence_wired(g_pw_conf);
        uint64_t now = ap_now_ns();
        pthread_mutex_lock(&g_pw_mx);
        g_pw_kind = kind;
        g_pw_stamp = now ? now : 1;
        pthread_mutex_unlock(&g_pw_mx);
        ts.tv_sec = PRESENCE_CHECK_MS / 1000;
        ts.tv_nsec = (long)(PRESENCE_CHECK_MS % 1000) * 1000000L;
        nanosleep(&ts, NULL);
    }
    return NULL;
}

int presence_start(const ap_conf *c)
{
    pthread_t t;
    pthread_attr_t a;
    int r;
    g_pw_conf = c;
    g_pw_t0 = ap_now_ns();
    if (pthread_attr_init(&a) != 0)
        return -1;
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    r = pthread_create(&t, &a, presence_thread, NULL);
    pthread_attr_destroy(&a);
    return r == 0 ? 0 : -1;
}

int presence_get(uint64_t now_ns, uint64_t *age_ns)
{
    int kind;
    uint64_t stamp, age, lim = (uint64_t)PRESENCE_STALE_MS * 1000000ull;
    pthread_mutex_lock(&g_pw_mx);
    kind = g_pw_kind;
    stamp = g_pw_stamp;
    pthread_mutex_unlock(&g_pw_mx);
    age = wl_elapsed_ns(now_ns, stamp ? stamp : g_pw_t0);
    if (age_ns)
        *age_ns = age;
    if (!stamp)
        return age < lim ? PRESENCE_WAIT : PRESENCE_STALE;
    return age > lim ? PRESENCE_STALE : kind;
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
