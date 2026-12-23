/* SPDX-License-Identifier: GPL-3.0-or-later */
/* In-session iAP2 link, see iaps.h. Header layout as wlcpd/iap2_link.h (iap2_build_packet): FF 5A, total length u16 big endian
 * (header + payload + payload checksum), control, seq, ack, session id, header checksum (the 9 header bytes sum to 0 mod 256);
 * a packet with payload is at least 11 bytes (one payload byte and its checksum). The payload checksum is the phone's business. */
#include "iaps.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include "events.h"
#include "wl_clock.h"
#include "wlcp_log.h"

static const uint8_t DETECT[6] = {0xFF, 0x55, 0x02, 0x00, 0xEE, 0x10};
#define HDR_LEN 9u

/* ---- splitter ---- */
void iaps_split_init(iaps_split *s, size_t max_pkt)
{
    memset(s, 0, sizeof *s);
    s->max_pkt = max_pkt > IAPS_MAX_PKT || max_pkt < HDR_LEN ? IAPS_MAX_PKT : max_pkt;
}

size_t iaps_split_room(const iaps_split *s) { return sizeof s->buf - s->len; }

size_t iaps_split_push(iaps_split *s, const uint8_t *p, size_t n)
{
    size_t k = iaps_split_room(s);
    if (n < k)
        k = n;
    memcpy(s->buf + s->len, p, k);
    s->len += k;
    return k;
}

void iaps_split_pop(iaps_split *s, size_t n)
{
    if (n > s->len)
        n = s->len;
    memmove(s->buf, s->buf + n, s->len - n);
    s->len -= n;
}

static void drop(iaps_split *s, size_t n)
{
    if (!s->in_garbage)
        s->resyncs++;
    s->in_garbage = 1;
    s->garbage += n;
    iaps_split_pop(s, n);
}

size_t iaps_split_next(iaps_split *s)
{
    for (;;) {
        const uint8_t *b = s->buf;
        if (!s->len)
            return 0;
        if (b[0] != 0xFF) {
            const uint8_t *f = memchr(b + 1, 0xFF, s->len - 1);
            drop(s, f ? (size_t)(f - b) : s->len);
            continue;
        }
        if (s->len < 2)
            return 0;
        if (b[1] == 0x55) {
            size_t k = s->len < sizeof DETECT ? s->len : sizeof DETECT;
            if (memcmp(b, DETECT, k)) {
                drop(s, 1);
                continue;
            }
            if (k < sizeof DETECT)
                return 0;
            s->in_garbage = 0;
            return sizeof DETECT;
        }
        if (b[1] == 0x5A) {
            unsigned sum = 0, i;
            size_t total;
            if (s->len < HDR_LEN)
                return 0;
            for (i = 0; i < HDR_LEN; i++)
                sum += b[i];
            total = (size_t)b[2] << 8 | b[3];
            if ((sum & 0xFF) || total < HDR_LEN || total == HDR_LEN + 1 || total > s->max_pkt) {
                drop(s, 1);
                continue;
            }
            if (s->len < total)
                return 0;
            s->in_garbage = 0;
            return total;
        }
        drop(s, 1);
    }
}

/* ---- link ---- */
void iaps_init(iaps_link *l, int enabled, unsigned port)
{
    memset(l, 0, sizeof *l);
    l->enabled = enabled;
    l->port = port;
    l->fd = -1;
    iaps_split_init(&l->rx, IAPS_MAX_PKT);
}

static uint64_t ms_ns(unsigned ms) { return (uint64_t)ms * 1000000ull; }

/* the wait before the next connect after a link of the owner ended: doubled for every link in a row that ended within
   IAPS_LONG_LINK_MS (it never synced or wlcpd keeps closing it), back to IAPS_RETRY_MS after a link that lived longer */
static unsigned retry_after_link(iaps_link *l, uint64_t now)
{
    unsigned ms = IAPS_RETRY_MS, i;
    if (wl_elapsed_ns(now, l->up_ns) >= ms_ns(IAPS_LONG_LINK_MS)) {
        l->short_links = 0;
        return ms;
    }
    l->short_links++;
    for (i = 1; i < l->short_links && ms < IAPS_BACKOFF_MAX_MS; i++)
        ms *= 2;
    if (ms > IAPS_BACKOFF_MAX_MS)
        ms = IAPS_BACKOFF_MAX_MS;
    if (ms > IAPS_RETRY_MS && !l->backoff_logged) {
        l->backoff_logged = 1;
        wlcp_log(WL_WARN, "iAP2 session link: %u links in a row ended within %u s, the next connect waits longer (%u s, doubled up "
                          "to %u s; logged once per session)", l->short_links, IAPS_LONG_LINK_MS / 1000u, ms / 1000u,
                 IAPS_BACKOFF_MAX_MS / 1000u);
    }
    return ms;
}

/* closes the socket only; the owner stays (a retry follows while it lives, see retry_after_link) */
static void drop_socket(iaps_link *l, const char *why, uint64_t now)
{
    if (l->fd >= 0) {
        close(l->fd);
        if (l->state == IAPS_UP) {
            wlcp_log(WL_INFO, "iAP2 session link closed (%s): to phone %lu packets / %lu bytes, from phone %lu messages / %lu bytes, "
                     "%lu resyncs (%lu bytes dropped), %lu phone bytes dropped", why, l->to_phone_pkts, l->to_phone_bytes,
                     l->from_phone_msgs, l->from_phone_bytes, l->rx.resyncs - l->resyncs0, l->rx.garbage - l->garbage0,
                     l->phone_dropped_bytes);
            if (l->owner) {
                events_iap_report(&l->owner->ev, now);
                l->next_try_ns = now + ms_ns(retry_after_link(l, now));
            }
        }
    }
    l->fd = -1;
    l->state = l->owner ? IAPS_WAIT : IAPS_IDLE;
    l->rx.len = 0;
    l->rx.in_garbage = 0;
    l->stall_ns = 0;
    /* buffered phone bytes belonged to the link that ended */
    if (l->txlen && l->tx_sess == l->owner)
        l->phone_dropped_bytes += l->txlen;
    l->txlen = 0;
    l->tx_sess = NULL;
    l->pre_msgs = l->pre_bytes = 0;
}

/* a new owner (or none): per-owner state starts again */
static void owner_reset(iaps_link *l)
{
    l->fail_logged = 0;
    l->pre_drop_logged = 0;
    l->owner_linked = 0;
    l->gap_msgs = l->gap_bytes = 0;
    l->short_links = 0;
    l->backoff_logged = 0;
}

void iaps_close(iaps_link *l, const char *why)
{
    uint64_t now = ap_now_ns();
    if (l->owner && l->state == IAPS_UP)
        events_iap_report(&l->owner->ev, now);
    l->owner = NULL;
    drop_socket(l, why, now);
    l->state = IAPS_IDLE;
    owner_reset(l);
}

void iaps_session_end(iaps_link *l, ap_session *ss)
{
    if (l->owner == ss)
        iaps_close(l, "session ended");
    if (l->tx_sess == ss) {
        l->txlen = 0;
        l->tx_sess = NULL;
        l->pre_msgs = l->pre_bytes = 0;
        l->pre_drop_logged = 0;
    }
}

static void connect_failed(iaps_link *l, int err, uint64_t now)
{
    if (l->fd >= 0)
        close(l->fd);
    l->fd = -1;
    l->state = IAPS_WAIT;
    l->next_try_ns = now + ms_ns(IAPS_RETRY_MS);
    if (!l->fail_logged)
        wlcp_log(WL_WARN, "iAP2 session link: wlcpd not reachable on port %u (errno %d), retried every %u s while the session lives",
                 l->port, err, IAPS_RETRY_MS / 1000u);
    l->fail_logged = 1;
}

static void write_out(iaps_link *l)
{
    while (l->state == IAPS_UP && l->txlen) {
        ssize_t n = send(l->fd, l->tx, l->txlen, 0);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                return;
            drop_socket(l, "write to wlcpd failed", ap_now_ns());
            return;
        }
        memmove(l->tx, l->tx + n, l->txlen - (size_t)n);
        l->txlen -= (size_t)n;
    }
}

static void went_up(iaps_link *l, uint64_t now)
{
    int buffered = (int)l->txlen;
    l->state = IAPS_UP;
    l->links++;
    l->fail_logged = 0;
    l->up_ns = now;
    if (l->tx_sess != l->owner) {
        l->txlen = 0;
        l->pre_msgs = l->pre_bytes = 0;
        buffered = 0;
    }
    l->tx_sess = l->owner;
    /* the phone bytes kept before the connection count for this link */
    l->to_phone_pkts = l->to_phone_bytes = l->phone_dropped_bytes = 0;
    l->from_phone_msgs = l->pre_msgs;
    l->from_phone_bytes = l->pre_bytes;
    l->pre_msgs = l->pre_bytes = 0;
    l->resyncs0 = l->rx.resyncs;
    l->garbage0 = l->rx.garbage;
    wlcp_log(WL_INFO, "iAP2 session link connected to wlcpd (port %u, link %lu, %d phone bytes waiting)", l->port, l->links, buffered);
    if (l->gap_msgs)
        wlcp_log(WL_INFO, "iAP2 session link: %lu phone messages / %lu bytes for the link that ended were dropped while reconnecting",
                 l->gap_msgs, l->gap_bytes);
    l->gap_msgs = l->gap_bytes = 0;
    l->owner_linked = 1;
    write_out(l);
}

static void try_connect(iaps_link *l, uint64_t now)
{
    struct sockaddr_in sa;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0 || net_nonblock(fd)) {
        int e = errno;
        if (fd >= 0)
            close(fd);
        connect_failed(l, e, now);
        return;
    }
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = (in_port_t)htons((uint16_t)l->port); /* QNX: the macro is int */
    sa.sin_addr.s_addr = htonl(0x7f000001u);
    l->fd = fd;
    l->connect_ns = now;
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) == 0) {
        went_up(l, now);
        return;
    }
    if (errno == EINPROGRESS || errno == EINTR) {
        l->state = IAPS_CONNECTING;
        return;
    }
    connect_failed(l, errno, now);
}

/* move whole packets from wlcpd to the event channel while it has room */
static void pump(iaps_link *l, uint64_t now)
{
    while (l->state == IAPS_UP && l->owner) {
        size_t n = iaps_split_next(&l->rx);
        int r;
        if (!n) {
            l->stall_ns = 0;
            return;
        }
        r = events_iap_send(&l->owner->ev, l->rx.buf, n);
        if (r == 1) {
            if (!l->stall_ns)
                l->stall_ns = now;
            return;
        }
        if (r < 0) {
            drop_socket(l, "event channel not usable", now);
            return;
        }
        l->stall_ns = 0;
        l->to_phone_pkts++;
        l->to_phone_bytes += n;
        iaps_split_pop(&l->rx, n);
    }
}

void iaps_tick(iaps_link *l, ap_session *ready, uint64_t now)
{
    if (!l->enabled)
        return;
    if (l->owner && l->owner != ready)
        iaps_close(l, !l->owner->active ? "session ended" : !events_connected(&l->owner->ev) ? "event channel closed"
                                                                                             : "another session is active");
    if (!ready)
        return;
    if (!l->owner) {
        l->owner = ready;
        l->state = IAPS_WAIT;
        l->next_try_ns = now;
        owner_reset(l);
        if (l->tx_sess && l->tx_sess != ready) {
            l->txlen = 0;
            l->tx_sess = NULL;
            l->pre_msgs = l->pre_bytes = 0;
        }
    }
    if (l->state == IAPS_WAIT && now >= l->next_try_ns)
        try_connect(l, now);
    if (l->state == IAPS_CONNECTING && wl_elapsed_ns(now, l->connect_ns) >= ms_ns(IAPS_CONNECT_MS))
        connect_failed(l, ETIMEDOUT, now);
    if (l->state == IAPS_UP) {
        pump(l, now);
        if (l->state == IAPS_UP && l->stall_ns && wl_elapsed_ns(now, l->stall_ns) >= ms_ns(IAPS_STALL_MS)) {
            wlcp_log(WL_WARN, "iAP2 session link: the event channel took no packet for %u s", IAPS_STALL_MS / 1000u);
            drop_socket(l, "event channel cannot keep up", now);
        }
    }
}

void iaps_from_phone(iaps_link *l, ap_session *ss, const uint8_t *p, size_t n, uint64_t now)
{
    if (!l->enabled || !n)
        return;
    if (l->state == IAPS_UP && ss == l->owner) {
        l->from_phone_msgs++;
        l->from_phone_bytes += n;
        if (n > IAPS_TX_CAP - l->txlen) {
            l->phone_dropped_bytes += n;
            wlcp_log(WL_WARN, "iAP2 session link: wlcpd does not read (%lu bytes pending)", (unsigned long)l->txlen);
            drop_socket(l, "wlcpd does not read", now);
            return;
        }
        memcpy(l->tx + l->txlen, p, n);
        l->txlen += n;
        write_out(l);
        return;
    }
    if (l->owner && ss != l->owner) {
        l->phone_dropped_bytes += n; /* a session that does not own the link */
        return;
    }
    if (l->owner && l->owner_linked) {
        /* reconnecting after a link of this session ended: these bytes belong to the dead link (the next one starts with
           wlcpd's DETECT), they must not open the new link */
        l->gap_msgs++;
        l->gap_bytes += n;
        return;
    }
    if (l->tx_sess != ss) {
        l->txlen = 0;
        l->tx_sess = ss;
        l->pre_msgs = l->pre_bytes = 0;
        l->pre_drop_logged = 0;
    }
    if (n > IAPS_PRE_CAP - l->txlen) {
        if (!l->pre_drop_logged)
            wlcp_log(WL_WARN, "iAP2 session link: not connected, %lu phone bytes dropped (%lu kept)", (unsigned long)n,
                     (unsigned long)l->txlen);
        l->pre_drop_logged = 1;
        l->phone_dropped_bytes += n;
        return;
    }
    memcpy(l->tx + l->txlen, p, n);
    l->txlen += n;
    l->pre_msgs++;
    l->pre_bytes += n;
}

static void on_ready(void *obj, int fd, short rev, uint64_t now)
{
    iaps_link *l = obj;
    if (fd != l->fd)
        return;
    if (l->state == IAPS_CONNECTING) {
        int err = 0;
        socklen_t sl = sizeof err;
        if (!(rev & (POLLOUT | POLLERR | POLLHUP)))
            return;
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &sl) < 0)
            err = errno;
        if (err) {
            connect_failed(l, err, now);
            return;
        }
        went_up(l, now);
        return;
    }
    if (l->state != IAPS_UP)
        return;
    if (rev & POLLOUT)
        write_out(l);
    if (l->state != IAPS_UP)
        return;
    if ((rev & (POLLIN | POLLHUP | POLLERR)) && iaps_split_room(&l->rx)) {
        ssize_t n = recv(fd, l->rx.buf + l->rx.len, iaps_split_room(&l->rx), 0);
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            drop_socket(l, n == 0 ? "wlcpd closed the connection" : "read from wlcpd failed", now);
            return;
        }
        if (n > 0) {
            l->rx.len += (size_t)n;
            pump(l, now);
        }
    }
}

void iaps_add_poll(iaps_link *l, ap_pollset *ps)
{
    short ev = 0;
    if (l->fd < 0)
        return;
    if (l->state == IAPS_CONNECTING)
        ev = POLLOUT;
    else if (l->state == IAPS_UP) {
        if (iaps_split_room(&l->rx))
            ev |= POLLIN;
        if (l->txlen)
            ev |= POLLOUT;
    }
    /* a full receive buffer (the event channel is behind) leaves the socket out: a hang-up would otherwise wake poll() at once
       again and again; the stall limit ends that state */
    if (ev)
        pollset_add(ps, l->fd, ev, on_ready, l);
}

int iaps_timeout_ms(const iaps_link *l, uint64_t now)
{
    uint64_t due;
    if (!l->enabled || !l->owner)
        return -1;
    if (l->state == IAPS_WAIT)
        due = l->next_try_ns;
    else if (l->state == IAPS_CONNECTING)
        due = l->connect_ns + ms_ns(IAPS_CONNECT_MS);
    else if (l->state == IAPS_UP && l->stall_ns)
        due = l->stall_ns + ms_ns(IAPS_STALL_MS);
    else
        return -1;
    return now >= due ? 0 : (int)((due - now) / 1000000u) + 1;
}
