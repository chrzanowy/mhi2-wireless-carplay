/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ap_net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "wlcp_log.h"

uint64_t ap_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

int net_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0)
        return -1;
    return fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 ? -1 : 0;
}

static int make_addr(const char *addr, unsigned port, struct sockaddr_in *sa)
{
    memset(sa, 0, sizeof *sa);
    sa->sin_family = AF_INET;
    sa->sin_port = (in_port_t)htons((uint16_t)port); /* QNX: the macros are int */
    /* never the wildcard (review A-K1): the factory wired receiver uses the same ports on its own interface */
    if (!addr || !*addr || inet_pton(AF_INET, addr, &sa->sin_addr) != 1 || sa->sin_addr.s_addr == htonl(INADDR_ANY)) {
        errno = EADDRNOTAVAIL;
        return -1;
    }
    return 0;
}

static int bound_port(int fd, uint16_t *bound)
{
    struct sockaddr_in sa;
    socklen_t sl = sizeof sa;
    if (getsockname(fd, (struct sockaddr *)&sa, &sl))
        return -1;
    if (bound)
        *bound = (uint16_t)ntohs(sa.sin_port);
    return 0;
}

int net_tcp_listen(const char *addr, unsigned port, int backlog, uint16_t *bound)
{
    struct sockaddr_in sa;
    int one = 1, fd;
    if (port > 65535 || make_addr(addr, port, &sa))
        return -1;
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) || listen(fd, backlog) || net_nonblock(fd) || bound_port(fd, bound)) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

int net_udp_bind(const char *addr, unsigned port, uint16_t *bound)
{
    struct sockaddr_in sa;
    int fd;
    if (port > 65535 || make_addr(addr, port, &sa))
        return -1;
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return -1;
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) || net_nonblock(fd) || bound_port(fd, bound)) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

unsigned net_test_accept_emfile;
static uint64_t g_accept_resume_ns;
static int g_accept_burst;

int net_accept_pause_ms(void)
{
    uint64_t now = ap_now_ns();
    if (now >= g_accept_resume_ns)
        return 0;
    return (int)((g_accept_resume_ns - now) / 1000000u) + 1;
}

int net_accept(int lfd, uint32_t *ip, uint16_t *port)
{
    struct sockaddr_in sa;
    socklen_t sl = sizeof sa;
    int one = 1, fd;
    if (net_test_accept_emfile) {
        net_test_accept_emfile--;
        fd = -1;
        errno = EMFILE;
    } else {
        fd = accept(lfd, (struct sockaddr *)&sa, &sl);
    }
    if (fd < 0) {
        int e = errno;
        if (e == EMFILE || e == ENFILE) {
            if (!g_accept_burst)
                wlcp_log(WL_WARN, "accept: out of file descriptors (%s), new connections paused for 1 s at a time",
                         e == EMFILE ? "EMFILE" : "ENFILE");
            g_accept_burst = 1;
            g_accept_resume_ns = ap_now_ns() + 1000000000ull;
        }
        errno = e;
        return -1;
    }
    g_accept_burst = 0;
    if (sa.sin_family != AF_INET || net_nonblock(fd)) {
        close(fd);
        return -1;
    }
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    if (ip)
        *ip = ntohl(sa.sin_addr.s_addr);
    if (port)
        *port = (uint16_t)ntohs(sa.sin_port);
    return fd;
}

int net_local_ip(int fd, uint32_t *ip)
{
    struct sockaddr_in sa;
    socklen_t sl = sizeof sa;
    if (getsockname(fd, (struct sockaddr *)&sa, &sl) || sa.sin_family != AF_INET)
        return -1;
    *ip = ntohl(sa.sin_addr.s_addr);
    return 0;
}

void net_mask_ip(uint32_t ip, char out[20]) { snprintf(out, 20, "x.x.x.%u", (unsigned)(ip & 0xff)); }

long net_sendto(int fd, const void *p, size_t n, uint32_t ip, uint16_t port)
{
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = (in_port_t)htons(port);
    sa.sin_addr.s_addr = htonl(ip);
    return (long)sendto(fd, p, n, 0, (struct sockaddr *)&sa, sizeof sa);
}

void pollset_reset(ap_pollset *ps)
{
    ps->n = 0;
    ps->dropped = 0;
}

void pollset_add(ap_pollset *ps, int fd, short events, ap_ready_fn fn, void *obj)
{
    if (fd < 0)
        return;
    if (ps->n >= AP_POLL_MAX) {
        ps->dropped++;
        return;
    }
    ps->pfd[ps->n].fd = fd;
    ps->pfd[ps->n].events = events;
    ps->pfd[ps->n].revents = 0;
    ps->fn[ps->n] = fn;
    ps->obj[ps->n] = obj;
    ps->n++;
}

int net_set_rcvbuf(int fd, unsigned bytes)
{
    int v = (int)bytes, got = 0;
    socklen_t l = sizeof got;
    /* above the stack's limit (kern.sbmax) the call fails with ENOBUFS and the default stays: halve down to 128 KB */
    while (setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &v, sizeof v)) {
        if (errno != ENOBUFS || v <= 131072)
            break;
        v /= 2;
    }
    if (getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &got, &l))
        return -1;
    return got;
}
