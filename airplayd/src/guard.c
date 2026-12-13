/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Pairing guard, see guard.h. */
#include "guard.h"
#include "hmi_ipc.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__) || defined(__QNX__) || defined(__NetBSD__)
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/route.h>
#include <netinet/in.h>
#define GUARD_HAVE_RTSYSCTL 1
#endif

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

void guard_init(ap_guard *g, const char *bt_phone_path, unsigned window_s, unsigned auth_gap_s)
{
    memset(g, 0, sizeof *g);
    snprintf(g->path, sizeof g->path, "%s", bt_phone_path ? bt_phone_path : "");
    g->window_s = window_s;
    g->auth_gap_s = auth_gap_s;
    g->mac_of = guard_arp_mac;
    g->mono_ms = mono_ms;
}

static guard_peer *find(ap_guard *g, uint32_t ip)
{
    int i;
    for (i = 0; i < GUARD_PEERS; i++)
        if (g->p[i].last_ns && g->p[i].ip == ip)
            return &g->p[i];
    return NULL;
}

static guard_peer *peer(ap_guard *g, uint32_t ip, uint64_t now)
{
    int i, old = -1;
    guard_peer *p = find(g, ip);
    if (p) {
        p->last_ns = now ? now : 1;
        return p;
    }
    /* a free slot, else the least recently seen unknown peer: a stream of new addresses cannot push a known phone out; only when
       every slot is known the oldest goes */
    for (i = 0; i < GUARD_PEERS; i++)
        if (!g->p[i].last_ns) {
            old = i;
            break;
        }
    if (old < 0)
        for (i = 0; i < GUARD_PEERS; i++)
            if (!g->p[i].known && (old < 0 || g->p[i].last_ns < g->p[old].last_ns))
                old = i;
    if (old < 0)
        for (old = 0, i = 1; i < GUARD_PEERS; i++)
            if (g->p[i].last_ns < g->p[old].last_ns)
                old = i;
    memset(&g->p[old], 0, sizeof g->p[old]);
    g->p[old].ip = ip;
    g->p[old].last_ns = now ? now : 1;
    return &g->p[old];
}

static unsigned secs_left(uint64_t until, uint64_t now)
{
    uint64_t s = (until - now + 999999999ull) / 1000000000ull;
    return s ? (unsigned)s : 1u;
}

static int count(uint64_t *win, unsigned *n, unsigned max, uint64_t now)
{
    if (!*win || now - *win >= GUARD_WIN_NS) {
        *win = now;
        *n = 0;
    }
    if (*n >= max)
        return -1;
    (*n)++;
    return 0;
}

unsigned guard_rate(ap_guard *g, int kind, uint32_t ip, uint64_t now)
{
    guard_peer *p;
    int k = kind == GUARD_SETUP ? 0 : 1;
    p = peer(g, ip, now);
    if (p->block_until_ns && now < p->block_until_ns)
        return secs_left(p->block_until_ns, now);
    if (count(&p->win_ns[k], &p->win_n[k], k ? GUARD_VERIFY_PER_IP : GUARD_SETUP_PER_IP, now))
        return secs_left(p->win_ns[k] + GUARD_WIN_NS, now);
    if (k && p->known) /* a known phone's pair-verify never waits for other addresses */
        return 0;
    if (count(&g->win_ns[k], &g->win_n[k], k ? GUARD_VERIFY_TOTAL : GUARD_SETUP_TOTAL, now)) {
        p->win_n[k]--; /* not this peer's fault */
        return secs_left(g->win_ns[k] + GUARD_WIN_NS, now);
    }
    return 0;
}

void guard_failed(ap_guard *g, uint32_t ip, uint64_t now)
{
    guard_peer *p = peer(g, ip, now);
    unsigned s;
    if (p->fails < 16)
        p->fails++;
    s = p->fails >= 6 ? GUARD_BACKOFF_MAX_S : 1u << p->fails; /* 2, 4, 8, 16, 32, 60 s */
    if (s > GUARD_BACKOFF_MAX_S)
        s = GUARD_BACKOFF_MAX_S;
    p->block_until_ns = now + (uint64_t)s * 1000000000ull;
}

void guard_succeeded(ap_guard *g, uint32_t ip)
{
    guard_peer *p = find(g, ip);
    if (p) {
        p->fails = 0;
        p->block_until_ns = 0;
        p->known = 1;
    }
}

static int hexv(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/* 12 hex digits, with or without ':' between the bytes */
static int parse_mac(const char *v, size_t n, uint8_t mac[6])
{
    size_t i = 0;
    int b;
    for (b = 0; b < 6; b++) {
        int h, l;
        if (b && i < n && v[i] == ':')
            i++;
        if (i + 2 > n || (h = hexv(v[i])) < 0 || (l = hexv(v[i + 1])) < 0)
            return -1;
        mac[b] = (uint8_t)(h << 4 | l);
        i += 2;
    }
    return i == n ? 0 : -1;
}

int guard_parse_record(const char *text, size_t n, guard_record *r)
{
    size_t o = 0;
    int v1 = 0, have_t = 0;
    char bt[40] = "", id[72] = "";
    memset(r, 0, sizeof *r);
    if (n > 512)
        return -1;
    while (o < n) {
        const char *tok, *val;
        size_t k, kl, vl;
        while (o < n && (text[o] == ' ' || text[o] == '\t' || text[o] == '\r' || text[o] == '\n'))
            o++;
        tok = text + o;
        while (o < n && text[o] != ' ' && text[o] != '\t' && text[o] != '\r' && text[o] != '\n')
            o++;
        k = (size_t)(text + o - tok);
        if (!k)
            continue;
        val = memchr(tok, '=', k);
        if (!val)
            continue;
        kl = (size_t)(val - tok);
        val++;
        vl = k - kl - 1;
#define KEY(s) (kl == sizeof(s) - 1 && !memcmp(tok, s, kl))
        if (KEY("v"))
            v1 = vl == 1 && val[0] == '1';
        else if (KEY("t") || KEY("ts_ms") || KEY("wifi_ts_ms")) {
            uint64_t t = 0;
            size_t i;
            if (!vl || vl > 19)
                return -1;
            for (i = 0; i < vl; i++) {
                if (val[i] < '0' || val[i] > '9')
                    return -1;
                t = t * 10u + (uint64_t)(val[i] - '0');
            }
            if (KEY("wifi_ts_ms")) {
                r->wifi_t = t;
                r->have_wifi_t = 1;
            } else {
                r->t = t;
                have_t = 1;
            }
        } else if (KEY("ip")) {
            char a[20];
            struct in_addr in;
            if (!vl || vl >= sizeof a)
                return -1;
            memcpy(a, val, vl);
            a[vl] = 0;
            if (inet_pton(AF_INET, a, &in) != 1)
                return -1;
            r->ip = ntohl(in.s_addr);
            r->have_ip = 1;
        } else if (KEY("mac")) {
            if (vl && !(vl == 1 && val[0] == '-')) {
                if (parse_mac(val, vl, r->mac))
                    return -1;
                r->have_mac = 1;
            }
        } else if (KEY("bt")) {
            if (vl < sizeof bt && !(vl == 1 && val[0] == '-')) {
                memcpy(bt, val, vl);
                bt[vl] = 0;
            }
        } else if (KEY("id") || KEY("dev")) {
            if (vl < sizeof id && !(vl == 1 && val[0] == '-')) {
                memcpy(id, val, vl);
                id[vl] = 0;
            }
        }
#undef KEY
    }
    if (bt[0] || id[0])
        snprintf(r->key, sizeof r->key, "%s|%s", bt, id);
    return v1 && have_t ? 0 : -1;
}

int guard_window(ap_guard *g, uint32_t ip, const char **why)
{
    char buf[520];
    guard_record r;
    ssize_t n;
    int fd;
    uint64_t now;
    *why = NULL;
    if (!g->path[0])
        return 0;
    fd = open(g->path, O_RDONLY);
    if (fd < 0) {
        *why = "no Bluetooth phone record (wlcpd has not handed the Wi-Fi over)";
        return -1;
    }
    n = read(fd, buf, sizeof buf);
    close(fd);
    if (n <= 0 || n > 512 || guard_parse_record(buf, (size_t)n, &r)) {
        *why = "Bluetooth phone record unreadable or malformed";
        return -1;
    }
    if (!r.have_wifi_t) {
        *why = "the Wi-Fi data was not handed over on the Bluetooth link yet";
        return -1;
    }
    /* the window runs from the handover (wlcpd's 0x5703 reply), once; the refreshed ts_ms of a living link does not extend it */
    now = g->mono_ms();
    if (r.wifi_t > now || now - r.wifi_t > (uint64_t)g->window_s * 1000u) {
        *why = "outside the pairing window of the Bluetooth handover";
        return -1;
    }
    if (g->used >= GUARD_PAIR_PER_HANDOVER && g->used_t == r.wifi_t) {
        *why = "this Bluetooth handover was already used by three pairings";
        return -1;
    }
    if (r.have_ip) {
        if (r.ip != ip) {
            *why = "not the address of the Bluetooth phone";
            return -1;
        }
    } else if (r.have_mac) {
        uint8_t mac[6];
        if (!g->mac_of || g->mac_of(ip, mac)) {
            *why = "the hotspot client's MAC address is unknown (ARP)";
            return -1;
        }
        if (memcmp(mac, r.mac, 6)) {
            *why = "not the hotspot client of the Bluetooth phone (MAC)";
            return -1;
        }
    }
    g->pending_t = r.wifi_t; /* the handover guard_consume uses up */
    return 0;
}

int guard_phone_bt(ap_guard *g, uint32_t ip, char bt[18])
{
    char buf[520];
    guard_record r;
    ssize_t n;
    int fd, i, k = 0;
    uint64_t now;
    uint8_t mac[6];
    char raw[18];
    bt[0] = 0;
    if (!g->path[0] || (fd = open(g->path, O_RDONLY)) < 0)
        return -1;
    n = read(fd, buf, sizeof buf);
    close(fd);
    if (n <= 0 || n > 512 || guard_parse_record(buf, (size_t)n, &r) || !r.have_wifi_t || !r.key[0] || r.key[0] == '|')
        return -1;
    now = g->mono_ms();
    if (r.wifi_t > now || now - r.wifi_t > (uint64_t)g->window_s * 1000u)
        return -1;
    if (r.have_ip ? r.ip != ip : !r.have_mac || !g->mac_of || g->mac_of(ip, mac) || memcmp(mac, r.mac, 6))
        return -1;
    for (i = 0; r.key[i] && r.key[i] != '|' && k < 17; i++)
        raw[k++] = r.key[i];
    raw[k] = 0;
    if (r.key[i] != '|' || hmi_normalize_bt(raw, bt)) {
        bt[0] = 0;
        return -1;
    }
    return 0;
}

void guard_consume(ap_guard *g)
{
    if (g->path[0]) {
        g->used = g->used && g->used_t == g->pending_t ? g->used + 1 : 1;
        g->used_t = g->pending_t;
    }
}

unsigned guard_auth_setup(ap_guard *g, uint32_t ip, uint64_t now)
{
    uint64_t gap = (uint64_t)g->auth_gap_s * 1000000000ull;
    guard_peer *p = peer(g, ip, now);
    if (p->auth_any && now - p->last_auth_ns < gap)
        return secs_left(p->last_auth_ns + gap, now);
    p->auth_any = 1;
    p->last_auth_ns = now;
    return 0;
}

#ifdef GUARD_HAVE_RTSYSCTL
#ifdef __APPLE__
#define RT_ALIGN 4u
#else
#define RT_ALIGN sizeof(long)
#endif
static size_t sa_round(unsigned len) { return len ? (size_t)(1u + ((len - 1u) | (RT_ALIGN - 1u))) : RT_ALIGN; }

int guard_arp_mac(uint32_t ip, uint8_t mac[6])
{
    int mib[6] = {CTL_NET, PF_ROUTE, 0, AF_INET, NET_RT_FLAGS, RTF_LLINFO};
    size_t need = 0;
    char *buf, *p, *end;
    int found = -1;
    if (sysctl(mib, 6, NULL, &need, NULL, 0) < 0 || !need)
        return -1;
    need += need / 4 + 1024;
    buf = malloc(need);
    if (!buf)
        return -1;
    if (sysctl(mib, 6, buf, &need, NULL, 0) < 0) {
        free(buf);
        return -1;
    }
    end = buf + need;
    for (p = buf; p + sizeof(struct rt_msghdr) <= end && found; ) {
        const struct rt_msghdr *rtm = (const struct rt_msghdr *)(const void *)p;
        const char *sp = p + sizeof *rtm, *mend = p + rtm->rtm_msglen;
        const struct sockaddr *dst = (const struct sockaddr *)(const void *)sp;
        if (!rtm->rtm_msglen || mend > end)
            break;
        p += rtm->rtm_msglen;
        if (!(rtm->rtm_addrs & RTA_DST) || !(rtm->rtm_addrs & RTA_GATEWAY) || sp + sizeof(struct sockaddr_in) > mend ||
            dst->sa_family != AF_INET ||
            ntohl(((const struct sockaddr_in *)(const void *)dst)->sin_addr.s_addr) != ip)
            continue;
        sp += sa_round(dst->sa_len);
        if (sp + sizeof(struct sockaddr_dl) > mend)
            continue;
        {
            const struct sockaddr_dl *sdl = (const struct sockaddr_dl *)(const void *)sp;
            if (sdl->sdl_family != AF_LINK || sdl->sdl_alen != 6 || (const char *)LLADDR(sdl) + 6 > mend)
                continue;
            memcpy(mac, LLADDR(sdl), 6);
            found = 0;
        }
    }
    free(buf);
    return found;
}
#else
int guard_arp_mac(uint32_t ip, uint8_t mac[6])
{
    (void)ip;
    (void)mac;
    return -1;
}
#endif
