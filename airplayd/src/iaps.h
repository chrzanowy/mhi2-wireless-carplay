/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The in-session iAP2 link (iAP2 inside the AirPlay session, IPC.md "In-session iAP2 link"). wlcpd runs the iAP2 accessory and
 * listens on 127.0.0.1:iap2_session_port; airplayd only carries bytes:
 *   wlcpd -> phone: the TCP byte stream is split into iAP2 link packets (a DETECT sequence FF 55 02 00 EE 10, or a packet
 *     FF 5A <u16 BE total length> <control> <seq> <ack> <session> <header checksum> [payload + payload checksum]); every packet
 *     goes to the phone as one POST /command {type: iAPSendMessage, params: {data: <packet>}} on the event channel. Garbage is
 *     dropped up to the next FF 55 / FF 5A that parses (counted).
 *   phone -> wlcpd: the data of every control-channel /command iAPSendMessage is written to the socket as it is.
 * One link at a time, owned by the active session once it has RECORD and a keyed event channel; it is closed when that session
 * ends or its event channel drops. A refused connect is retried every IAPS_RETRY_MS while the session lives. No payload byte is
 * ever logged, only counts. */
#ifndef AP_IAPS_H
#define AP_IAPS_H
#include <stddef.h>
#include <stdint.h>

#include "ap_net.h"
#include "setup.h"

#define IAPS_MAX_PKT 65535u              /* the 16-bit total length of a link packet */
#define IAPS_RX_CAP (IAPS_MAX_PKT + 4096u) /* wlcpd -> phone: bytes waiting to become whole packets */
#define IAPS_TX_CAP (256u * 1024u)       /* phone -> wlcpd while connected: more pending = wlcpd does not read, link closed */
#define IAPS_PRE_CAP (64u * 1024u)       /* phone -> wlcpd before the first link of a session is connected */
#define IAPS_RETRY_MS 2000u
/* reconnect back-off: a link that ends within IAPS_LONG_LINK_MS of connecting doubles the wait before the next connect
   (2, 4, 8, 16 s, then IAPS_BACKOFF_MAX_MS); a link that lived longer resets it to IAPS_RETRY_MS */
#define IAPS_LONG_LINK_MS 60000u
#define IAPS_BACKOFF_MAX_MS 30000u
#define IAPS_CONNECT_MS 2000u            /* a connect still pending after this long counts as failed */
#define IAPS_STALL_MS 10000u             /* a packet the event channel had no room for this long: link closed */

/* ---- packet splitter (pure; unit tested) ---- */
typedef struct {
    uint8_t buf[IAPS_RX_CAP];
    size_t len, max_pkt;
    int in_garbage;
    unsigned long resyncs;      /* garbage runs (each ended by a packet that parsed) */
    unsigned long garbage;      /* bytes dropped */
} iaps_split;

void iaps_split_init(iaps_split *s, size_t max_pkt); /* max_pkt <= IAPS_MAX_PKT; larger packets count as garbage */
size_t iaps_split_room(const iaps_split *s);
size_t iaps_split_push(iaps_split *s, const uint8_t *p, size_t n); /* copies what fits; returns that count */
/* Length of the whole packet (DETECT or link packet) at s->buf, 0 = more bytes needed. Drops garbage before it. */
size_t iaps_split_next(iaps_split *s);
void iaps_split_pop(iaps_split *s, size_t n);

/* ---- the link ---- */
enum { IAPS_IDLE = 0, IAPS_WAIT, IAPS_CONNECTING, IAPS_UP };

typedef struct {
    int enabled;
    unsigned port;
    int state, fd;
    ap_session *owner;          /* the session the link belongs to (IDLE: none) */
    uint64_t next_try_ns, connect_ns, stall_ns;
    int fail_logged;            /* connect failure logged for this owner */
    iaps_split rx;
    uint8_t tx[IAPS_TX_CAP];    /* phone -> wlcpd */
    size_t txlen;
    ap_session *tx_sess;        /* the session the buffered phone bytes came from */
    int pre_drop_logged;
    unsigned long pre_msgs, pre_bytes; /* phone messages / bytes kept before the connection */
    int owner_linked;           /* a link of the owner was up: phone bytes while reconnecting are dropped, not kept */
    unsigned long gap_msgs, gap_bytes; /* phone messages / bytes dropped while reconnecting (logged at the next connect) */
    uint64_t up_ns;             /* when the current link connected */
    unsigned short_links;       /* links of this owner in a row that ended within IAPS_LONG_LINK_MS */
    int backoff_logged;
    /* counters of the current link (logged at close) */
    unsigned long to_phone_pkts, to_phone_bytes, from_phone_msgs, from_phone_bytes, phone_dropped_bytes;
    unsigned long resyncs0, garbage0;
    unsigned long links;        /* connections made since start */
} iaps_link;

void iaps_init(iaps_link *l, int enabled, unsigned port);
/* Called every loop round after the poll callbacks: ready = the active session when it has RECORD and a keyed event channel,
   else NULL. Opens, retries, closes, moves waiting packets to the event channel, checks the stall limit. */
void iaps_tick(iaps_link *l, ap_session *ready, uint64_t now);
/* The session was closed (any reason, active or not; airplayd calls it from session_close): its link and its buffered bytes
   go, so a later session in the same control connection slot never inherits them. */
void iaps_session_end(iaps_link *l, ap_session *ss);
/* params.data of a control-channel iAPSendMessage of session ss (empty = nothing to do). */
void iaps_from_phone(iaps_link *l, ap_session *ss, const uint8_t *p, size_t n, uint64_t now);
void iaps_close(iaps_link *l, const char *why); /* close the socket and forget the owner */
void iaps_add_poll(iaps_link *l, ap_pollset *ps);
int iaps_timeout_ms(const iaps_link *l, uint64_t now); /* -1 = no timer */
#endif
