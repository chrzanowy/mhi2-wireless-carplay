/* SPDX-License-Identifier: GPL-3.0-or-later
 * iAP2 link layer, accessory side. See iap2_link.h. */
#include "iap2_link.h"

#include <stdlib.h>
#include <string.h>

const uint8_t iap2_detect_seq[6] = {0xFF, 0x55, 0x02, 0x00, 0xEE, 0x10};

uint8_t iap2_cksum(const uint8_t *p, size_t n)
{
    unsigned s = 0;
    while (n--)
        s += *p++;
    return (uint8_t)(-(int)(s & 0xFF));
}

void iap2_link_default_params(iap2_link_params *p)
{
    memset(p, 0, sizeof *p);
    p->version = 1;
    p->max_outstanding = 4;
    p->max_pkt_len = 0x1000;
    p->retrans_ms = 2000;
    p->cumack_ms = 22;
    p->max_retrans = 30;
    p->max_cumack = 1;
    p->n_sessions = 1;
    p->sess[0].id = 1;
    p->sess[0].type = IAP2_SESSION_CONTROL;
    p->sess[0].version = 2;
}

void iap2_link_bt_params(iap2_link_params *p)
{
    memset(p, 0, sizeof *p);
    p->version = 1;
    p->max_outstanding = 4;
    p->max_pkt_len = 0xFFFF;
    p->retrans_ms = 4000;
    p->cumack_ms = 500;
    p->max_retrans = 4;
    p->max_cumack = 3;
    p->n_sessions = 3;
    p->sess[0].id = 10;
    p->sess[0].type = IAP2_SESSION_CONTROL;
    p->sess[0].version = 2;
    p->sess[1].id = 11;
    p->sess[1].type = IAP2_SESSION_EA;
    p->sess[1].version = 1;
    p->sess[2].id = 12;
    p->sess[2].type = IAP2_SESSION_FILE;
    p->sess[2].version = 2;
}

void iap2_link_wifi_params(iap2_link_params *p)
{
    iap2_link_bt_params(p);
    p->retrans_ms = 0;
    p->cumack_ms = 0;
    p->max_retrans = 0;
    p->max_cumack = 0;
}

void iap2_link_set_syn_timing(iap2_link *l, unsigned resend_ms, unsigned max_syns)
{
    l->syn_timing_set = 1;
    l->syn_resend_ms = resend_ms ? resend_ms : 500;
    l->syn_max = max_syns;
}

int iap2_build_packet(uint8_t *out, size_t cap, uint8_t ctrl, uint8_t seq, uint8_t ack, uint8_t session, const uint8_t *payload,
                      size_t plen)
{
    size_t total = IAP2_HDR_LEN + (plen ? plen + 1 : 0);
    if (total > 0xFFFF || total > cap)
        return -1;
    out[0] = IAP2_SOF0;
    out[1] = IAP2_SOF1;
    out[2] = (uint8_t)(total >> 8);
    out[3] = (uint8_t)total;
    out[4] = ctrl;
    out[5] = seq;
    out[6] = ack;
    out[7] = session;
    out[8] = iap2_cksum(out, 8);
    if (plen) {
        memcpy(out + 9, payload, plen);
        out[9 + plen] = iap2_cksum(payload, plen);
    }
    return (int)total;
}

static int due(uint32_t now, uint32_t deadline) { return (int32_t)(now - deadline) >= 0; }

static int until(uint32_t now, uint32_t deadline)
{
    int32_t d = (int32_t)(deadline - now);
    return d < 0 ? 0 : (int)d;
}

static void tx_raw(iap2_link *l, const uint8_t *p, size_t n)
{
    l->st_tx_pkts++;
    if (l->cb.tx)
        l->cb.tx(l->cb.ctx, p, n);
}

static void set_state(iap2_link *l, iap2_link_state st, int why)
{
    l->state = st;
    if (l->cb.on_state)
        l->cb.on_state(l->cb.ctx, st, why);
}

static void win_clear(iap2_link *l)
{
    unsigned i;
    for (i = 0; i < IAP2_MAX_WINDOW; i++) {
        free(l->win[i].pkt);
        l->win[i].pkt = NULL;
    }
    l->win_head = l->win_count = 0;
}

int iap2_link_init(iap2_link *l, const iap2_link_params *own, const iap2_link_cb *cb, uint8_t initial_seq)
{
    memset(l, 0, sizeof *l);
    if (own->max_pkt_len < 64 || own->n_sessions == 0 || own->n_sessions > IAP2_MAX_SESSIONS || own->max_outstanding == 0)
        return -1;
    l->own = *own;
    l->neg = *own;
    l->cb = *cb;
    l->init_seq = initial_seq;
    l->send_seq = initial_seq;
    l->rx_cap = own->max_pkt_len;
    l->rx = malloc(l->rx_cap);
    return l->rx ? 0 : -1;
}

void iap2_link_free(iap2_link *l)
{
    win_clear(l);
    free(l->rx);
    l->rx = NULL;
}

iap2_link_state iap2_link_get_state(const iap2_link *l) { return l->state; }

size_t iap2_link_max_payload(const iap2_link *l)
{
    return l->neg.max_pkt_len > IAP2_HDR_LEN + 1 ? (size_t)l->neg.max_pkt_len - IAP2_HDR_LEN - 1 : 0;
}

/* ---- SYN payload ---- */

static int build_syn_payload(const iap2_link_params *p, uint8_t *out)
{
    unsigned i, n = 0;
    out[n++] = p->version;
    out[n++] = p->max_outstanding;
    out[n++] = (uint8_t)(p->max_pkt_len >> 8);
    out[n++] = (uint8_t)p->max_pkt_len;
    out[n++] = (uint8_t)(p->retrans_ms >> 8);
    out[n++] = (uint8_t)p->retrans_ms;
    out[n++] = (uint8_t)(p->cumack_ms >> 8);
    out[n++] = (uint8_t)p->cumack_ms;
    out[n++] = p->max_retrans;
    out[n++] = p->max_cumack;
    for (i = 0; i < p->n_sessions; i++) {
        out[n++] = p->sess[i].id;
        out[n++] = p->sess[i].type;
        out[n++] = p->sess[i].version;
    }
    return (int)n;
}

int iap2_link_parse_syn(const uint8_t *p, size_t len, iap2_link_params *out)
{
    size_t i;
    if (len < 10 || (len - 10) % 3 || (len - 10) / 3 > IAP2_MAX_SESSIONS)
        return -1;
    memset(out, 0, sizeof *out);
    out->version = p[0];
    out->max_outstanding = p[1];
    out->max_pkt_len = (uint16_t)((p[2] << 8) | p[3]);
    out->retrans_ms = (uint16_t)((p[4] << 8) | p[5]);
    out->cumack_ms = (uint16_t)((p[6] << 8) | p[7]);
    out->max_retrans = p[8];
    out->max_cumack = p[9];
    out->n_sessions = (uint8_t)((len - 10) / 3);
    for (i = 0; i < out->n_sessions; i++) {
        out->sess[i].id = p[10 + 3 * i];
        out->sess[i].type = p[11 + 3 * i];
        out->sess[i].version = p[12 + 3 * i];
    }
    return 0;
}

static void send_syn(iap2_link *l, uint32_t now)
{
    uint8_t pl[10 + 3 * IAP2_MAX_SESSIONS], pk[IAP2_HDR_LEN + sizeof pl + 1];
    int n = build_syn_payload(&l->own, pl);
    int t = iap2_build_packet(pk, sizeof pk, IAP2_CTRL_SYN, l->init_seq, 0, 0, pl, (size_t)n);
    l->syn_at = now;
    l->syn_tries++;
    tx_raw(l, pk, (size_t)t);
}

static void send_ack(iap2_link *l)
{
    uint8_t pk[IAP2_HDR_LEN];
    iap2_build_packet(pk, sizeof pk, IAP2_CTRL_ACK, l->send_seq, l->recv_seq, 0, NULL, 0);
    l->ack_sent = l->recv_seq;
    l->ack_pending = 0;
    l->ack_count = 0;
    tx_raw(l, pk, sizeof pk);
}

int iap2_link_start(iap2_link *l, uint32_t now)
{
    if (l->state != IAP2_LINK_IDLE && l->state != IAP2_LINK_DEAD)
        return IAP2_ERR_STATE;
    win_clear(l);
    l->send_seq = l->init_seq;
    l->syn_tries = 0;
    l->neg = l->own;
    set_state(l, IAP2_LINK_SYN_SENT, IAP2_WHY_NONE);
    send_syn(l, now);
    return 0;
}

#define DETECT_RESEND_MS 1000

void iap2_link_detect_start(iap2_link *l, uint32_t now)
{
    l->detect_mode = 1;
    l->detect_at = now + DETECT_RESEND_MS;
    tx_raw(l, iap2_detect_seq, 6);
}

static void pick_control(iap2_link *l)
{
    unsigned i;
    l->have_control = 0;
    for (i = 0; i < l->neg.n_sessions; i++)
        if (l->neg.sess[i].type == IAP2_SESSION_CONTROL) {
            l->control_id = l->neg.sess[i].id;
            l->have_control = 1;
            break;
        }
}

/* Peer SYN without ACK: answer with SYN+ACK. Our proposal is adjusted to what the peer asks for. The session list is the
 * peer's, restricted to the types we offer (guess: the real phone behaviour over Bluetooth is not captured yet). */
static void answer_syn(iap2_link *l, uint8_t peer_seq, const iap2_link_params *peer, uint32_t now)
{
    iap2_link_params r = l->own;
    uint8_t pl[10 + 3 * IAP2_MAX_SESSIONS], pk[IAP2_HDR_LEN + sizeof pl + 1];
    unsigned i, j, n = 0;
    int pn, t;
    (void)now;
    r.retrans_ms = peer->retrans_ms;
    r.cumack_ms = peer->cumack_ms;
    r.max_retrans = peer->max_retrans;
    r.max_cumack = peer->max_cumack;
    if (peer->max_outstanding && peer->max_outstanding < r.max_outstanding)
        r.max_outstanding = peer->max_outstanding;
    for (i = 0; i < peer->n_sessions && n < IAP2_MAX_SESSIONS; i++)
        for (j = 0; j < l->own.n_sessions; j++)
            if (peer->sess[i].type == l->own.sess[j].type) {
                r.sess[n] = peer->sess[i];
                if (l->own.sess[j].version < r.sess[n].version)
                    r.sess[n].version = l->own.sess[j].version;
                n++;
                break;
            }
    r.n_sessions = (uint8_t)n;
    win_clear(l);
    l->neg = r;
    l->neg.max_pkt_len = peer->max_pkt_len; /* limit for what we send */
    l->recv_seq = peer_seq;
    l->rx_data = 0;
    l->send_seq = l->init_seq;
    l->ack_sent = peer_seq;
    l->ack_pending = 0;
    l->ack_count = 0;
    pick_control(l);
    pn = build_syn_payload(&r, pl);
    t = iap2_build_packet(pk, sizeof pk, IAP2_CTRL_SYN | IAP2_CTRL_ACK, l->init_seq, peer_seq, 0, pl, (size_t)pn);
    tx_raw(l, pk, (size_t)t);
    if (!l->have_control)
        set_state(l, IAP2_LINK_DEAD, IAP2_WHY_BAD_SYN);
    else
        set_state(l, IAP2_LINK_UP, IAP2_WHY_SYNC_OK);
}

static void handle_syn_ack(iap2_link *l, uint8_t seq, uint8_t ack, const uint8_t *pl, size_t plen, uint32_t now)
{
    iap2_link_params p;
    (void)now;
    /* late SYN+ACK: our SYN and the peer's crossed (or the peer's SYN was an old one held by the carrier). We answered the peer's
       SYN first and took its session list; the peer then answered OUR SYN, so its SYN+ACK is what it uses now: take it, as long
       as no data went either way on this link yet */
    int late = l->accept_late_synack && l->state == IAP2_LINK_UP && !l->rx_data && l->send_seq == l->init_seq && !l->win_count;
    if ((l->state != IAP2_LINK_SYN_SENT && !late) || ack != l->init_seq)
        return;
    if (iap2_link_parse_syn(pl, plen, &p) || p.version != l->own.version || p.max_pkt_len < 64 || p.max_outstanding == 0) {
        set_state(l, IAP2_LINK_DEAD, IAP2_WHY_BAD_SYN);
        return;
    }
    l->neg = p; /* the SYN+ACK values are the ones in force (the real phone mirrors our timings) */
    pick_control(l);
    if (!l->have_control) {
        set_state(l, IAP2_LINK_DEAD, IAP2_WHY_BAD_SYN);
        return;
    }
    l->recv_seq = seq;
    l->rx_data = 0;
    l->send_seq = l->init_seq;
    send_ack(l);
    set_state(l, IAP2_LINK_UP, IAP2_WHY_SYNC_OK);
}

/* ---- sequence / ack ---- */

static unsigned win_limit(const iap2_link *l)
{
    unsigned n = l->neg.max_outstanding;
    return n < 1 ? 1 : (n > IAP2_MAX_WINDOW ? IAP2_MAX_WINDOW : n);
}

static iap2_txslot *win_at(iap2_link *l, unsigned i) { return &l->win[(l->win_head + i) % IAP2_MAX_WINDOW]; }

static void retransmit_slot(iap2_link *l, iap2_txslot *s, uint32_t now)
{
    s->pkt[6] = l->recv_seq; /* refresh the ack field and the header checksum */
    s->pkt[8] = iap2_cksum(s->pkt, 8);
    s->sent_at = now;
    s->tries++;
    l->st_retrans++;
    l->ack_pending = 0;
    l->ack_sent = l->recv_seq;
    tx_raw(l, s->pkt, s->len);
}

static void process_ack(iap2_link *l, uint8_t ack)
{
    while (l->win_count) {
        iap2_txslot *s = win_at(l, 0);
        if ((uint8_t)(ack - s->seq) >= 128)
            break;
        free(s->pkt);
        s->pkt = NULL;
        l->win_head = (l->win_head + 1) % IAP2_MAX_WINDOW;
        l->win_count--;
    }
}

static void handle_eak(iap2_link *l, const uint8_t *pl, size_t plen, uint32_t now)
{
    unsigned i;
    size_t k;
    for (i = 0; i < l->win_count; i++) {
        iap2_txslot *s = win_at(l, i);
        int seen = 0;
        for (k = 0; k < plen; k++)
            if (pl[k] == s->seq)
                seen = 1;
        if (!seen)
            retransmit_slot(l, s, now);
    }
}

static void handle_packet(iap2_link *l, const uint8_t *h, const uint8_t *pl, size_t plen, uint32_t now)
{
    uint8_t ctrl = h[4], seq = h[5], ack = h[6], sess = h[7];
    l->st_rx_pkts++;
    if (ctrl & IAP2_CTRL_SYN) {
        if (ctrl & IAP2_CTRL_ACK)
            handle_syn_ack(l, seq, ack, pl, plen, now);
        else {
            iap2_link_params p;
            if (iap2_link_parse_syn(pl, plen, &p) || p.version != l->own.version || p.max_pkt_len < 64) {
                set_state(l, IAP2_LINK_DEAD, IAP2_WHY_BAD_SYN);
                return;
            }
            answer_syn(l, seq, &p, now);
        }
        return;
    }
    if (l->state != IAP2_LINK_UP && l->state != IAP2_LINK_SLEEP)
        return;
    if (ctrl & IAP2_CTRL_RST) {
        win_clear(l);
        set_state(l, IAP2_LINK_DEAD, IAP2_WHY_PEER_RST);
        return;
    }
    if (ctrl & IAP2_CTRL_SLP) {
        set_state(l, IAP2_LINK_SLEEP, IAP2_WHY_PEER_SLEEP);
        return;
    }
    if (ctrl & IAP2_CTRL_ACK)
        process_ack(l, ack);
    if (ctrl & IAP2_CTRL_EAK) {
        handle_eak(l, pl, plen, now);
        return;
    }
    if (plen == 0)
        return; /* pure ack */
    if ((uint8_t)(seq - l->recv_seq) != 1) {
        if ((uint8_t)(l->recv_seq - seq) < 128)
            l->st_dup++;
        else
            l->st_ooo++;
        send_ack(l); /* tell the peer where we are (no reorder buffer: go-back-N) */
        return;
    }
    if (l->state == IAP2_LINK_SLEEP)
        set_state(l, IAP2_LINK_UP, IAP2_WHY_NONE);
    l->recv_seq = seq;
    l->rx_data++;
    if (++l->ack_count >= l->neg.max_cumack) {
        /* deliver first, the callback may send and thereby piggyback the ack */
        l->ack_pending = 1;
        l->ack_due = now;
    } else if (!l->ack_pending) {
        l->ack_pending = 1;
        l->ack_due = now + l->neg.cumack_ms;
    }
    if (l->cb.on_data)
        l->cb.on_data(l->cb.ctx, sess, pl, plen);
    if (l->ack_pending && l->ack_count >= l->neg.max_cumack && l->state == IAP2_LINK_UP)
        send_ack(l);
}

size_t iap2_link_input(iap2_link *l, const uint8_t *data, size_t n, uint32_t now)
{
    size_t n0 = n;
    while (n) {
        size_t take = l->rx_cap - l->rx_len;
        if (take > n)
            take = n;
        memcpy(l->rx + l->rx_len, data, take);
        l->rx_len += take;
        data += take;
        n -= take;
        for (;;) {
            size_t total, drop;
            uint8_t *b = l->rx;
            if (l->rx_len == 0)
                break;
            if (b[0] != IAP2_SOF0) {
                for (drop = 1; drop < l->rx_len && b[drop] != IAP2_SOF0; drop++)
                    ;
                memmove(b, b + drop, l->rx_len - drop);
                l->rx_len -= drop;
                continue;
            }
            if (l->rx_len >= 2 && b[1] == 0x55) { /* detect sequence */
                if (l->rx_len < 6)
                    break;
                if (!memcmp(b, iap2_detect_seq, 6)) {
                    l->st_detect++;
                    if (l->restart_on_detect && l->rx_data && (l->state == IAP2_LINK_UP || l->state == IAP2_LINK_SLEEP)) {
                        /* only once the link carried data: right after sync it is the echo of our own detect bytes (or
                           the phone's buffered detect), and a real restart of the phone brings its SYN, answered below */
                        /* the peer starts a new link: this one ends here, the rest of the input belongs to the new one.
                           The bytes after the detect sequence in rx all came with this call (an earlier call that held the
                           whole detect sequence would have handled it then), so they are given back as not taken. */
                        size_t left = l->rx_len - 6 + n;
                        if (left > n0)
                            left = n0;
                        l->rx_len = 0;
                        win_clear(l);
                        set_state(l, IAP2_LINK_DEAD, IAP2_WHY_PEER_DETECT);
                        return n0 - left;
                    }
                    if (!l->detect_mode)
                        tx_raw(l, iap2_detect_seq, 6); /* the real phone echoes it (driver log); we echo too (guess) */
                    else if (!l->detect_peer && l->state == IAP2_LINK_IDLE) {
                        l->detect_peer = 1;
                        memmove(b, b + 6, l->rx_len - 6);
                        l->rx_len -= 6;
                        iap2_link_start(l, now); /* LIVI and xcertplay: negotiation starts on the peer's marker */
                        continue;
                    }
                    l->detect_peer = 1;
                    memmove(b, b + 6, l->rx_len - 6);
                    l->rx_len -= 6;
                    continue;
                }
            }
            if (l->rx_len >= 2 && b[1] != IAP2_SOF1 && b[1] != 0x55) {
                memmove(b, b + 1, --l->rx_len);
                continue;
            }
            if (l->rx_len < IAP2_HDR_LEN)
                break;
            total = (size_t)((b[2] << 8) | b[3]);
            if (b[1] != IAP2_SOF1 || iap2_cksum(b, 8) != b[8] || total < IAP2_HDR_LEN || total > l->rx_cap) {
                l->st_bad_hdr++;
                memmove(b, b + 1, --l->rx_len); /* resynchronise on the next FF */
                continue;
            }
            if (l->rx_len < total)
                break;
            if (total == IAP2_HDR_LEN)
                handle_packet(l, b, NULL, 0, now);
            else if (total == IAP2_HDR_LEN + 1 || iap2_cksum(b + 9, total - 10) != b[total - 1])
                l->st_bad_payload++; /* dropped; the peer retransmits */
            else
                handle_packet(l, b, b + 9, total - 10, now);
            memmove(b, b + total, l->rx_len - total);
            l->rx_len -= total;
        }
    }
    return n0;
}

int iap2_link_poll(iap2_link *l, uint32_t now)
{
    int next = -1, d;
    if (l->detect_mode && l->state == IAP2_LINK_IDLE) {
        if (due(now, l->detect_at)) {
            tx_raw(l, iap2_detect_seq, 6);
            l->detect_at = now + DETECT_RESEND_MS;
        }
        return until(now, l->detect_at);
    }
    if (l->state == IAP2_LINK_SYN_SENT) {
        unsigned every = l->syn_timing_set ? l->syn_resend_ms : l->own.retrans_ms;
        unsigned most = l->syn_timing_set ? l->syn_max : l->own.max_retrans;
        uint32_t dl = l->syn_at + every;
        if (due(now, dl)) {
            if ((most || !l->syn_timing_set) && l->syn_tries >= most) {
                set_state(l, IAP2_LINK_DEAD, IAP2_WHY_SYN_TIMEOUT);
                return -1;
            }
            send_syn(l, now);
            dl = l->syn_at + every;
        }
        return until(now, dl);
    }
    if (l->state != IAP2_LINK_UP)
        return -1;
    if (l->win_count) {
        iap2_txslot *s = win_at(l, 0);
        uint32_t dl = s->sent_at + l->neg.retrans_ms;
        if (due(now, dl)) {
            unsigned i;
            if (s->tries >= l->neg.max_retrans) {
                win_clear(l);
                set_state(l, IAP2_LINK_DEAD, IAP2_WHY_RETRANS_EXHAUSTED);
                return -1;
            }
            for (i = 0; i < l->win_count; i++)
                retransmit_slot(l, win_at(l, i), now);
            dl = s->sent_at + l->neg.retrans_ms;
        }
        next = until(now, dl);
    }
    if (l->ack_pending) {
        if (due(now, l->ack_due))
            send_ack(l);
        else {
            d = until(now, l->ack_due);
            if (next < 0 || d < next)
                next = d;
        }
    }
    return next;
}

int iap2_link_send(iap2_link *l, uint8_t session_id, const uint8_t *payload, size_t len, uint32_t now)
{
    iap2_txslot *s;
    int t;
    if (l->state != IAP2_LINK_UP)
        return IAP2_ERR_STATE;
    if (len == 0 || len > iap2_link_max_payload(l))
        return IAP2_ERR_SIZE;
    if (l->zero_ack) { /* session link, Wi-Fi profile: never decided from the negotiated values (see iap2_link.h) */
        uint8_t *pk = malloc(IAP2_HDR_LEN + len + 1);
        if (!pk)
            return IAP2_ERR;
        l->send_seq++;
        t = iap2_build_packet(pk, IAP2_HDR_LEN + len + 1, IAP2_CTRL_ACK, l->send_seq, l->recv_seq, session_id, payload, len);
        l->ack_pending = 0;
        l->ack_count = 0;
        l->ack_sent = l->recv_seq;
        tx_raw(l, pk, (size_t)t);
        free(pk);
        return 0;
    }
    if (l->win_count >= win_limit(l))
        return IAP2_ERR_FULL;
    s = win_at(l, l->win_count);
    s->pkt = malloc(IAP2_HDR_LEN + len + 1);
    if (!s->pkt)
        return IAP2_ERR;
    l->send_seq++;
    t = iap2_build_packet(s->pkt, IAP2_HDR_LEN + len + 1, IAP2_CTRL_ACK, l->send_seq, l->recv_seq, session_id, payload, len);
    s->len = (size_t)t;
    s->seq = l->send_seq;
    s->tries = 0;
    s->sent_at = now;
    l->win_count++;
    l->ack_pending = 0;
    l->ack_count = 0;
    l->ack_sent = l->recv_seq;
    tx_raw(l, s->pkt, s->len);
    return 0;
}

int iap2_link_send_control(iap2_link *l, const uint8_t *payload, size_t len, uint32_t now)
{
    if (!l->have_control)
        return IAP2_ERR_STATE;
    return iap2_link_send(l, l->control_id, payload, len, now);
}

int iap2_link_send_rst(iap2_link *l)
{
    uint8_t pk[IAP2_HDR_LEN];
    iap2_build_packet(pk, sizeof pk, IAP2_CTRL_RST, l->send_seq, l->recv_seq, 0, NULL, 0);
    tx_raw(l, pk, sizeof pk);
    win_clear(l);
    set_state(l, IAP2_LINK_DEAD, IAP2_WHY_NONE);
    return 0;
}
