/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Based on LIVI by Lasse Heitgres (https://github.com/f-io/LIVI), GPL-3.0-or-later */
/* Event channel, see events.h. Translated from LIVI livi-cp/src/stack/events.rs (on_event_connection, on_event_bytes,
 * send_event_command, send_hid, send_night_mode, force_keyframe) and commands.rs (requestUI, requestSiri) to a poll() state
 * machine. */
#include "events.h"

#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "bplist.h"
#include "pair.h"
#include "rtsp.h"
#include "wlcp_log.h"

#define PLIST_TYPE "application/x-apple-binary-plist"

void events_init(ap_events *e)
{
    memset(e, 0, sizeof *e);
    e->lfd = e->fd = -1;
}

static void drop_conn(ap_events *e)
{
    if (e->fd >= 0)
        close(e->fd);
    e->fd = -1;
    e->keyed = 0;
    e->olen = e->ilen = e->plainlen = 0;
}

int events_open(ap_events *e, const char *addr, unsigned port, uint32_t peer_ip, const uint8_t shared[32])
{
    events_close(e);
    e->lfd = net_tcp_listen(addr, port, 2, &e->port);
    if (e->lfd < 0)
        return -1;
    e->peer_ip = peer_ip;
    memcpy(e->shared, shared, 32);
    return 0;
}

void events_close(ap_events *e)
{
    drop_conn(e);
    if (e->lfd >= 0)
        close(e->lfd);
    e->lfd = -1;
    memset(e->shared, 0, sizeof e->shared);
    memset(&e->rd, 0, sizeof e->rd);
    memset(&e->wr, 0, sizeof e->wr);
    e->plen = 0;
    e->pend_out = 0;
    e->iap_head = e->iap_cnt = 0;
    e->iap_pend = 0;
}

int events_connected(const ap_events *e) { return e->fd >= 0 && e->keyed; }

/* seal as much of the pending plaintext as fits into out (whole messages only) */
static void seal_pending(ap_events *e)
{
    size_t off = 0;
    while (off < e->plen) {
        rtsp_msg m;
        long r;
        size_t need;
        if (rtsp_parse(e->pend + off, e->plen - off, EV_PEND_CAP, &m) != RTSP_OK)
            break; /* cannot happen: we queue whole messages */
        need = m.total + (m.total / FRAME_HAP_MAX_PLAIN + 1) * FRAME_OVERHEAD;
        if (need > EV_OUT_CAP - e->olen)
            break;
        r = frame_seal_stream(&e->wr, e->pend + off, m.total, e->out + e->olen, EV_OUT_CAP - e->olen);
        if (r < 0)
            break;
        e->olen += (size_t)r;
        off += m.total;
        e->sent++;
    }
    if (off) {
        memmove(e->pend, e->pend + off, e->plen - off);
        e->plen -= off;
        e->pend_out += off;
        /* iAP requests that went out with it */
        while (e->iap_cnt && e->iap_end[e->iap_head] <= e->pend_out) {
            e->iap_pend -= e->iap_len[e->iap_head];
            e->iap_head = (e->iap_head + 1) % EV_IAP_RING;
            e->iap_cnt--;
        }
    }
}

static void cseq_mark(ap_events *e, unsigned long cseq, int iap)
{
    unsigned b = (unsigned)(cseq % EV_CSEQ_MAP);
    if (iap)
        e->iap_cseq[b / 8] = (uint8_t)(e->iap_cseq[b / 8] | (1u << (b % 8)));
    else
        e->iap_cseq[b / 8] = (uint8_t)(e->iap_cseq[b / 8] & ~(1u << (b % 8)));
}

static int cseq_is_iap(const ap_events *e, unsigned long cseq)
{
    unsigned b = (unsigned)(cseq % EV_CSEQ_MAP);
    return (e->iap_cseq[b / 8] >> (b % 8)) & 1;
}

void events_iap_report(ap_events *e, uint64_t now)
{
    if (!e->iap_bad_unlogged)
        return;
    wlcp_log(WL_WARN, "events: %lu more non-200 replies to iAPSendMessage (last status %d), %lu in all on this channel",
             e->iap_bad_unlogged, e->iap_bad_last, e->iap_bad);
    e->iap_bad_unlogged = 0;
    e->iap_bad_log_ns = now;
}

/* a non-200 reply to an iAPSendMessage: the phone may answer every link packet that way, so not one line each */
static void iap_bad_reply(ap_events *e, int status, unsigned long cs, uint64_t now)
{
    e->iap_bad++;
    e->iap_bad_last = status;
    if (e->iap_bad == 1) {
        wlcp_log(WL_WARN, "events: phone answered %d to iAPSendMessage cseq %lu (more such replies are summed up, at most one line "
                          "per %u s)", status, cs, EV_IAP_BAD_LOG_MS / 1000u);
        e->iap_bad_log_ns = now;
        return;
    }
    e->iap_bad_unlogged++;
    if (now - e->iap_bad_log_ns >= (uint64_t)EV_IAP_BAD_LOG_MS * 1000000ull)
        events_iap_report(e, now);
}

static void flush(ap_events *e)
{
    while (e->fd >= 0 && e->olen) {
        ssize_t n = send(e->fd, e->out, e->olen, 0);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                return;
            wlcp_log(WL_WARN, "events: send failed (errno %d), channel dropped", errno);
            drop_conn(e);
            return;
        }
        memmove(e->out, e->out + n, e->olen - (size_t)n);
        e->olen -= (size_t)n;
        if (e->plen)
            seal_pending(e);
    }
}

int events_send_plist(ap_events *e, const uint8_t *plist, size_t n)
{
    int len;
    if (e->lfd < 0 && e->fd < 0) {
        e->dropped++;
        return -1;
    }
    e->cseq++;
    len = rtsp_write_request(e->pend + e->plen, EV_PEND_CAP - e->plen, "POST", "/command", "RTSP/1.0", e->cseq, NULL, PLIST_TYPE,
                             plist, n);
    if (len < 0) {
        e->cseq--;
        e->dropped++;
        wlcp_log(WL_WARN, "events: queue full, command dropped (%lu bytes)", (unsigned long)n);
        return -1;
    }
    cseq_mark(e, e->cseq, 0);
    e->plen += (size_t)len;
    if (events_connected(e)) {
        seal_pending(e);
        flush(e);
    }
    return 0;
}

static bpw_node g_nodes[64];
static char g_arena[256];
static uint8_t g_plist[2048];

static int send_built(ap_events *e, bp_writer *w, uint32_t root, const char *what)
{
    long n = bpw_serialize(w, root, g_plist, sizeof g_plist);
    if (n < 0) {
        wlcp_log(WL_ERROR, "events: %s not serialized (%s)", what, bp_strerror((int)n));
        return -1;
    }
    /* forceKeyFrame (the cluster's periodic keyframes, several a second) and hidSendReport (every touch move) are counted in
       the statistics, not logged one by one: at the unit's log_level 3 they pushed the session start out of airplayd.log
       within 5 minutes (car test 2026-12-13). Every other event (setNightMode, requestUI, changeModes, ...) stays visible. */
    if (strcmp(what, "forceKeyFrame") && strcmp(what, "hidSendReport"))
        wlcp_log(WL_DEBUG, "events: > %s (%ld bytes, cseq %lu)", what, n, e->cseq + 1);
    return events_send_plist(e, g_plist, (size_t)n);
}

int events_force_keyframe(ap_events *e, const char *uuid)
{
    bp_writer w;
    uint32_t r, p;
    bpw_init(&w, g_nodes, 64, g_arena, sizeof g_arena);
    r = bpw_dict(&w);
    bpw_put_str(&w, r, "type", "forceKeyFrame");
    p = bpw_dict(&w);
    if (uuid)
        bpw_put_str(&w, p, "uuid", uuid);
    bpw_put(&w, r, "params", p);
    return send_built(e, &w, r, "forceKeyFrame");
}

int events_request_ui(ap_events *e, const char *url)
{
    bp_writer w;
    uint32_t r, p;
    bpw_init(&w, g_nodes, 64, g_arena, sizeof g_arena);
    r = bpw_dict(&w);
    bpw_put_str(&w, r, "type", "requestUI");
    if (url) {
        p = bpw_dict(&w);
        bpw_put_str(&w, p, "url", url);
        bpw_put(&w, r, "params", p);
    }
    return send_built(e, &w, r, "requestUI");
}

int events_set_night_mode(ap_events *e, int night)
{
    bp_writer w;
    uint32_t r, p;
    bpw_init(&w, g_nodes, 64, g_arena, sizeof g_arena);
    r = bpw_dict(&w);
    bpw_put_str(&w, r, "type", "setNightMode");
    p = bpw_dict(&w);
    bpw_put_bool(&w, p, "nightMode", night);
    bpw_put(&w, r, "params", p);
    return send_built(e, &w, r, "setNightMode");
}

int events_change_modes(ap_events *e, const ap_mode_req *q, unsigned n)
{
    bp_writer w;
    uint32_t r, p, arr;
    unsigned i;
    bpw_init(&w, g_nodes, 64, g_arena, sizeof g_arena);
    r = bpw_dict(&w);
    bpw_put_str(&w, r, "type", "changeModes");
    p = bpw_dict(&w);
    arr = bpw_array(&w);
    for (i = 0; i < n; i++) {
        uint32_t d = bpw_dict(&w);
        bpw_put_uint(&w, d, "resourceID", q[i].resource_id);
        bpw_put_uint(&w, d, "transferType", q[i].transfer_type);
        if (q[i].priority)
            bpw_put_uint(&w, d, "transferPriority", q[i].priority);
        if (q[i].take_c)
            bpw_put_uint(&w, d, "takeConstraint", q[i].take_c);
        if (q[i].borrow_c)
            bpw_put_uint(&w, d, "borrowConstraint", q[i].borrow_c);
        if (q[i].unborrow_c)
            bpw_put_uint(&w, d, "unborrowConstraint", q[i].unborrow_c);
        bpw_add(&w, arr, d);
    }
    bpw_put(&w, p, "resources", arr);
    bpw_put(&w, r, "params", p);
    return send_built(e, &w, r, "changeModes");
}

int events_hid_report(ap_events *e, uint32_t uid, const uint8_t *report, size_t n)
{
    bp_writer w;
    uint32_t r;
    bpw_init(&w, g_nodes, 64, g_arena, sizeof g_arena);
    r = bpw_dict(&w);
    bpw_put_str(&w, r, "type", "hidSendReport");
    bpw_put_str(&w, r, "uuid", bpw_printf(&w, "%x", (unsigned)uid));
    bpw_put_data(&w, r, "hidReport", report, n);
    return send_built(e, &w, r, "hidSendReport");
}

int events_request_siri(ap_events *e, unsigned action)
{
    bp_writer w;
    uint32_t r, p;
    bpw_init(&w, g_nodes, 64, g_arena, sizeof g_arena);
    r = bpw_dict(&w);
    bpw_put_str(&w, r, "type", "requestSiri");
    p = bpw_dict(&w);
    bpw_put_uint(&w, p, "siriAction", action);
    bpw_put(&w, r, "params", p);
    return send_built(e, &w, r, "requestSiri");
}

static bpw_node g_inodes[8];
static char g_iarena[16];
static uint8_t g_iplist[EV_IAP_MAX + 128];

int events_iap_send(ap_events *e, const uint8_t *pkt, size_t n)
{
    bp_writer w;
    uint32_t r, p;
    long len;
    int q;
    const size_t head = 256; /* request line and headers, generous */
    if (!events_connected(e) || n > EV_IAP_MAX)
        return -1;
    /* checked before the plist is built: a stalled link asks again every loop round */
    if (e->plen + n + 128 + head > EV_PEND_CAP - EV_PEND_RESERVE || e->iap_cnt >= EV_IAP_RING ||
        (e->iap_pend && e->iap_pend + n + 128 + head > EV_IAP_PEND_MAX))
        return 1;
    bpw_init(&w, g_inodes, 8, g_iarena, sizeof g_iarena);
    r = bpw_dict(&w);
    bpw_put_str(&w, r, "type", "iAPSendMessage");
    p = bpw_dict(&w);
    bpw_put_data(&w, p, "data", pkt, n);
    bpw_put(&w, r, "params", p);
    len = bpw_serialize(&w, r, g_iplist, sizeof g_iplist);
    if (len < 0)
        return -1;
    if (e->plen + (size_t)len + head > EV_PEND_CAP - EV_PEND_RESERVE ||
        (e->iap_pend && e->iap_pend + (size_t)len + head > EV_IAP_PEND_MAX))
        return 1;
    e->cseq++;
    q = rtsp_write_request(e->pend + e->plen, EV_PEND_CAP - e->plen, "POST", "/command", "RTSP/1.0", e->cseq, NULL, PLIST_TYPE,
                           g_iplist, (size_t)len);
    if (q < 0) {
        e->cseq--;
        return 1;
    }
    cseq_mark(e, e->cseq, 1);
    e->plen += (size_t)q;
    {
        unsigned t = (e->iap_head + e->iap_cnt) % EV_IAP_RING;
        e->iap_end[t] = e->pend_out + e->plen;
        e->iap_len[t] = (size_t)q;
        e->iap_cnt++;
        e->iap_pend += (size_t)q;
    }
    e->iap_sent++;
    seal_pending(e);
    flush(e);
    return 0;
}

static void on_accept(void *obj, int fd, short rev, uint64_t now)
{
    ap_events *e = obj;
    uint32_t ip;
    uint16_t port;
    pair_channel_keys k;
    char mask[20];
    int c;
    (void)rev;
    (void)now;
    if (fd != e->lfd)
        return;
    c = net_accept(e->lfd, &ip, &port);
    if (c < 0)
        return;
    net_mask_ip(ip, mask);
    /* one keyed connection per pair-verify secret (review B-W1): the event keys come from that secret alone and both nonce
       counters start at 0 on a connection, so a second connection (a reconnect, or after a new session SETUP on the same
       control connection) would reuse (key, nonce) pairs. The phone gets new keys by verifying a new control connection. */
    if (ip != e->peer_ip || e->fd >= 0 || e->keyed_once) {
        wlcp_log(WL_WARN, "events: connection from %s refused (%s)", mask,
                 ip != e->peer_ip ? "not the phone" : e->fd >= 0 ? "already connected" : "one connection per pair-verify");
        close(c);
        e->refused++;
        return;
    }
    if (pair_derive_events_keys(e->shared, 32, &k) != PAIR_OK) {
        close(c);
        return;
    }
    e->fd = c;
    e->closed_by_phone_ns = 0;
    frame_dir_init(&e->rd, k.read_key);
    frame_dir_init(&e->wr, k.write_key);
    frame_dir_set_max(&e->wr, FRAME_HAP_MAX_PLAIN);
    memset(&k, 0, sizeof k);
    e->keyed = 1;
    e->keyed_once = 1;
    e->connects++;
    wlcp_log(WL_INFO, "events: phone connected from %s, %lu bytes queued", mask, (unsigned long)e->plen);
    seal_pending(e);
    flush(e);
}

static void handle_messages(ap_events *e, uint64_t now)
{
    size_t off = 0;
    for (;;) {
        rtsp_msg m;
        int r = rtsp_parse(e->plain + off, e->plainlen - off, EV_IN_CAP, &m);
        if (r == RTSP_NEED_MORE)
            break;
        if (r != RTSP_OK) {
            wlcp_log(WL_WARN, "events: bad message from the phone (%s), channel dropped", rtsp_strerror(r));
            drop_conn(e);
            return;
        }
        if (m.is_response) {
            unsigned long cs = 0;
            e->replies++;
            e->last_status = m.status;
            if (rtsp_get_ulong(&m, "CSeq", &cs) == 0)
                e->last_reply_cseq = cs;
            if (m.status != 200) {
                e->bad_replies++;
                if (cs && cseq_is_iap(e, cs))
                    iap_bad_reply(e, m.status, cs, now);
                else
                    wlcp_log(WL_WARN, "events: phone answered %d to cseq %lu", m.status, cs);
            }
        } else { /* a request from the phone on the event channel: acknowledge (LIVI does the same) */
            uint8_t resp[256], sealed[256 + 2 * FRAME_OVERHEAD];
            size_t cl = 0;
            const char *cseq = rtsp_get(&m, "CSeq", &cl);
            int n = rtsp_write_response(resp, sizeof resp, m.proto, m.prlen, 200, cseq, cl, NULL, NULL, NULL, 0);
            long s;
            e->requests_in++;
            wlcp_log(WL_INFO, "events: request %.*s from the phone (%lu body bytes), answered 200", (int)(m.mlen > 16 ? 16 : m.mlen),
                     m.method, (unsigned long)m.blen);
            if (n > 0 && (s = frame_seal_stream(&e->wr, resp, (size_t)n, sealed, sizeof sealed)) > 0 &&
                (size_t)s <= EV_OUT_CAP - e->olen) {
                memcpy(e->out + e->olen, sealed, (size_t)s);
                e->olen += (size_t)s;
            }
        }
        off += m.total;
    }
    if (off) {
        memmove(e->plain, e->plain + off, e->plainlen - off);
        e->plainlen -= off;
    }
}

static void on_conn(void *obj, int fd, short rev, uint64_t now)
{
    ap_events *e = obj;
    if (fd != e->fd)
        return;
    if (rev & POLLIN)
        e->last_rx_ns = now;
    if (rev & POLLOUT)
        flush(e);
    if (e->fd < 0)
        return;
    if (rev & (POLLIN | POLLHUP | POLLERR)) {
        ssize_t n = recv(e->fd, e->in + e->ilen, EV_IN_CAP - e->ilen, 0);
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            wlcp_log(WL_INFO, "events: phone closed the event channel (sent %u, replies %u)", e->sent, e->replies);
            drop_conn(e);
            e->closed_by_phone_ns = now ? now : 1;
            return;
        }
        if (n < 0)
            return;
        e->ilen += (size_t)n;
        for (;;) {
            size_t used = 0, pl = 0;
            int r = frame_open(&e->rd, e->in, e->ilen, e->plain + e->plainlen, EV_IN_CAP - e->plainlen, &used, &pl);
            if (r == FRAME_NEED_MORE)
                break;
            if (r != FRAME_OK) {
                wlcp_log(WL_WARN, "events: frame error %d, channel dropped", r);
                drop_conn(e);
                return;
            }
            memmove(e->in, e->in + used, e->ilen - used);
            e->ilen -= used;
            e->plainlen += pl;
        }
        if (e->ilen == EV_IN_CAP) {
            wlcp_log(WL_WARN, "%s", "events: input overflow, channel dropped");
            drop_conn(e);
            return;
        }
        handle_messages(e, now);
        flush(e);
    }
}

void events_add_poll(ap_events *e, ap_pollset *ps)
{
    if (e->lfd >= 0 && !net_accept_pause_ms())
        pollset_add(ps, e->lfd, POLLIN, on_accept, e);
    if (e->fd >= 0)
        pollset_add(ps, e->fd, (short)(POLLIN | (e->olen ? POLLOUT : 0)), on_conn, e);
}
