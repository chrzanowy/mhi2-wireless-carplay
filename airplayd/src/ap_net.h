/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Small POSIX socket helpers (IPv4: the phone used IPv4 on the car's hotspot in every capture), the monotonic clock, address
 * masking for the log (last octet only), and a poll set with one callback per descriptor. */
#ifndef AP_NET_H
#define AP_NET_H
#include <stddef.h> /* first: the QNX 6.5 headers need this order */
#include <poll.h>
#include <stdint.h>

uint64_t ap_now_ns(void);                         /* CLOCK_MONOTONIC */
int net_nonblock(int fd);
/* addr NULL or "0.0.0.0" = any; port 0 = a free port. Return the descriptor (non-blocking, close-on-exec) or -1. */
int net_tcp_listen(const char *addr, unsigned port, int backlog, uint16_t *bound);
int net_udp_bind(const char *addr, unsigned port, uint16_t *bound);
/* asks for SO_RCVBUF = bytes; returns the size the stack granted (getsockopt), or -1 with errno */
int net_set_rcvbuf(int fd, unsigned bytes);
/* ip in host order. accept() failing with EMFILE/ENFILE pauses every listener of the process for 1 s (one log line per burst):
   the callers leave their listening sockets out of the poll set while net_accept_pause_ms() > 0, otherwise poll() reports the
   pending connection at once again and the loop spins. */
int net_accept(int lfd, uint32_t *ip, uint16_t *port);
int net_accept_pause_ms(void);                    /* 0 = accepting, else the ms left of the pause */
extern unsigned net_test_accept_emfile;           /* tests only: the next N net_accept() calls fail with EMFILE */
int net_local_ip(int fd, uint32_t *ip);
void net_mask_ip(uint32_t ip, char out[20]);     /* "x.x.x.23" */
/* sendto an IPv4 host-order address */
long net_sendto(int fd, const void *p, size_t n, uint32_t ip, uint16_t port);

typedef void (*ap_ready_fn)(void *obj, int fd, short revents, uint64_t now);
#define AP_POLL_MAX 64
typedef struct {
    struct pollfd pfd[AP_POLL_MAX];
    ap_ready_fn fn[AP_POLL_MAX];
    void *obj[AP_POLL_MAX];
    int n, dropped;
} ap_pollset;
void pollset_reset(ap_pollset *ps);
void pollset_add(ap_pollset *ps, int fd, short events, ap_ready_fn fn, void *obj);
#endif
