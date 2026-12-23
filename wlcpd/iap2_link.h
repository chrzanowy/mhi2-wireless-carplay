/* SPDX-License-Identifier: GPL-3.0-or-later
 * iAP2 link layer (packet framing, link synchronisation, sequence/ack, retransmission) for the accessory side.
 * Transport independent: bytes come in through iap2_link_input(), go out through the tx callback, time is injected
 * (monotonic milliseconds, uint32, wrap safe). No threads, no sockets, no allocation after init except one packet
 * copy per unacknowledged packet.
 *
 * Header, checksum and SYN payload layout are taken from the unit's own driver (ipod-drvr-iap2.so link_send_pkt,
 * link_build_syn, cksum) and its real log; EAK/RST/SLP bits are from memory of the public iAP2 description. */
#ifndef IAP2_LINK_H
#define IAP2_LINK_H

#include <stddef.h>
#include <stdint.h>

#include "wl_clock.h"

#define IAP2_SOF0 0xFF
#define IAP2_SOF1 0x5A
#define IAP2_HDR_LEN 9
#define IAP2_CTRL_SYN 0x80
#define IAP2_CTRL_ACK 0x40
#define IAP2_CTRL_EAK 0x20 /* from memory, unverified (driver never uses it) */
#define IAP2_CTRL_RST 0x10 /* from memory, unverified */
#define IAP2_CTRL_SLP 0x08 /* from memory, unverified */

#define IAP2_MAX_SESSIONS 4
#define IAP2_MAX_WINDOW 8
#define IAP2_SESSION_CONTROL 0
#define IAP2_SESSION_FILE 1
#define IAP2_SESSION_EA 2

#define IAP2_ERR (-1)
#define IAP2_ERR_FULL (-2)  /* send window full, try again after an ack */
#define IAP2_ERR_STATE (-3) /* link not up */
#define IAP2_ERR_SIZE (-4)

/* The six detect bytes and the "not supported" answer (driver rodata 0x24d64 / 0x24d5c). */
extern const uint8_t iap2_detect_seq[6];

typedef struct {
    uint8_t id, type, version;
} iap2_session_def;

typedef struct {
    uint8_t version;         /* 1 */
    uint8_t max_outstanding; /* packets in flight */
    uint16_t max_pkt_len;    /* total packet length we accept (header + payload + checksum) */
    uint16_t retrans_ms;     /* retransmission timeout */
    uint16_t cumack_ms;      /* cumulative acknowledgement timeout */
    uint8_t max_retrans;
    uint8_t max_cumack; /* acks may be held back until this many packets arrived */
    uint8_t n_sessions;
    iap2_session_def sess[IAP2_MAX_SESSIONS];
} iap2_link_params;

typedef enum { IAP2_LINK_IDLE = 0, IAP2_LINK_SYN_SENT, IAP2_LINK_UP, IAP2_LINK_SLEEP, IAP2_LINK_DEAD } iap2_link_state;

/* reasons passed to on_state */
enum { IAP2_WHY_NONE = 0, IAP2_WHY_SYNC_OK, IAP2_WHY_RETRANS_EXHAUSTED, IAP2_WHY_PEER_RST, IAP2_WHY_BAD_SYN, IAP2_WHY_PEER_SLEEP,
       IAP2_WHY_SYN_TIMEOUT, IAP2_WHY_PEER_DETECT };

typedef struct {
    void *ctx;
    void (*tx)(void *ctx, const uint8_t *data, size_t len);
    void (*on_data)(void *ctx, uint8_t session_id, const uint8_t *payload, size_t len);
    void (*on_state)(void *ctx, iap2_link_state st, int why);
} iap2_link_cb;

typedef struct {
    uint8_t *pkt;
    size_t len;
    uint8_t seq;
    uint8_t tries;
    uint64_t sent_at;
} iap2_txslot;

typedef struct {
    iap2_link_params own;  /* what we propose */
    iap2_link_params neg;  /* what is in force after synchronisation */
    iap2_link_cb cb;
    iap2_link_state state;
    uint8_t init_seq;
    uint8_t send_seq;      /* seq of the last packet with payload (or the SYN) we sent */
    uint8_t recv_seq;      /* last in-order seq received */
    uint8_t ack_sent;      /* last ack value sent */
    uint8_t control_id;
    int have_control;
    uint8_t *rx;
    size_t rx_cap, rx_len;
    iap2_txslot win[IAP2_MAX_WINDOW];
    unsigned win_head, win_count;
    wl_deadline ack;       /* armed = an ACK is owed, sent at the latest then */
    unsigned ack_count;
    uint64_t syn_at;
    int detect_mode, detect_peer;
    wl_deadline detect;    /* the next detect sequence (detect_mode) */
    unsigned syn_tries;
    /* SYN resend timing (iap2_link_set_syn_timing): 0/0 = the retransmission values of `own` */
    int syn_timing_set;
    unsigned syn_resend_ms, syn_max;
    int restart_on_detect; /* a detect sequence while the link is up and has delivered data ends it (IAP2_WHY_PEER_DETECT); off
                              by default */
    unsigned rx_data;      /* in-order data packets delivered since the last synchronisation */
    int accept_late_synack; /* a SYN+ACK to our SYN after we answered the peer's SYN (crossed SYNs) replaces the values, before
                               any data; off by default */
    int zero_ack; /* fire-and-forget sending (iap2_link_send): set only by the session-link transport for its own Wi-Fi profile
                     (session_link_profile = wifi), never by Bluetooth; off by default. It does not follow the negotiated values: a
                     peer that proposes 0 retransmissions on a link without the flag gets the classic window as before, and with the
                     flag our side stays zero-ack even when the peer's SYN or SYN+ACK carries retransmission values (the carrier is
                     TCP, nothing is lost below us; our acknowledgements still follow the negotiated cumulative-ack values) */
    /* statistics */
    unsigned st_bad_hdr, st_bad_payload, st_dup, st_ooo, st_retrans, st_rx_pkts, st_tx_pkts, st_detect;
} iap2_link;

uint8_t iap2_cksum(const uint8_t *p, size_t n);

/* Link parameters as the two open receiver stacks put them in their SYN over Bluetooth (LIVI livi_sock.rs run_bluetooth with
 * iap2-link/src/lib.rs LinkEngine::new, xcertplay Iap2LinkChannel.kt WIRELESS_LINK_CONFIG with Iap2LinkEngine.kt
 * localSynchronization): 4 outstanding, 0xFFFF packet length, 4000 ms retransmission, 500 ms cumulative ack, 4 retransmissions,
 * 3 packets per cumulative ack, sessions control 10/0/2, external accessory 11/2/1, file transfer 12/1/2. The unit's own USB
 * driver (iap2_link_default_params) agrees on 4 outstanding and control version 2 and differs in the rest. */
void iap2_link_bt_params(iap2_link_params *p);
/* Link parameters for the iAP2 link inside the AirPlay session (Wi-Fi transport), as LIVI (livi_sock.rs with iap2-link
 * lib.rs) and xcertplay (Iap2LinkChannel.kt, "zero-acknowledgement mode matches the Wi-Fi transport") put them in their SYN:
 * version 1, 4 outstanding, 0xFFFF packet length, retransmission timeout 0, cumulative ack timeout 0, 0 retransmissions,
 * 0 packets per cumulative ack, the same three sessions as iap2_link_bt_params. The carrier below is reliable (TCP), so a
 * retransmission timeout or count of 0 means: no retransmission (see iap2_link_send). */
void iap2_link_wifi_params(iap2_link_params *p);
/* SYN resend interval and number of SYNs (0 = no limit) used while waiting for the peer's SYN+ACK, instead of the retransmission
 * values of the proposal (which are 0 in the Wi-Fi profile). LIVI and xcertplay resend every 500 ms. Call after init. */
void iap2_link_set_syn_timing(iap2_link *l, unsigned resend_ms, unsigned max_syns);
/* Detect mode: send the six detect bytes now and every 1000 ms while the link is idle; a detect sequence from the peer is not
 * echoed in this mode (we already sent ours) and starts our SYN at once (both references enter negotiation on the peer's marker). */
void iap2_link_detect_start(iap2_link *l, uint64_t now);

/* Defaults for Bluetooth: version 1, 4 outstanding, 4096 byte packets, 2000 ms retransmit, 22 ms cumulative ack,
 * 30 retries, one control session (id 1, type 0, version 2). Values follow the unit's USB driver where it has them. */
void iap2_link_default_params(iap2_link_params *p);

/* 0 on success. initial_seq is the first sequence number (random on a real run, fixed in tests). */
int iap2_link_init(iap2_link *l, const iap2_link_params *own, const iap2_link_cb *cb, uint8_t initial_seq);
void iap2_link_free(iap2_link *l);

/* Initiate synchronisation (send SYN). A peer SYN arriving without this call is answered with SYN+ACK. */
int iap2_link_start(iap2_link *l, uint64_t now);
/* Feed received bytes (any chunking). Returns the number of bytes taken: n, except when a detect sequence ends the link
 * (restart_on_detect, IAP2_WHY_PEER_DETECT): then the bytes after it are not taken (they belong to the next link, the caller
 * feeds them into the new one). */
size_t iap2_link_input(iap2_link *l, const uint8_t *data, size_t n, uint64_t now);
/* Run timers. Returns milliseconds until the next deadline, or -1 when no timer is armed. */
int iap2_link_poll(iap2_link *l, uint64_t now);
/* Send one payload on a session (data packet with ack). IAP2_ERR_FULL when the window is full. With zero_ack (the session
 * link in the Wi-Fi profile) the packet is sent and not kept:
 * nothing waits for its acknowledgement and the window never fills. */
int iap2_link_send(iap2_link *l, uint8_t session_id, const uint8_t *payload, size_t len, uint64_t now);
int iap2_link_send_control(iap2_link *l, const uint8_t *payload, size_t len, uint64_t now);
size_t iap2_link_max_payload(const iap2_link *l);
int iap2_link_send_rst(iap2_link *l);
iap2_link_state iap2_link_get_state(const iap2_link *l);
/* Parse the SYN payload of a packet (for tests and logging). Returns 0 or -1. */
int iap2_link_parse_syn(const uint8_t *payload, size_t len, iap2_link_params *out);
/* Build a whole packet (header + payload + payload checksum) into out; returns its length or -1. */
int iap2_build_packet(uint8_t *out, size_t cap, uint8_t ctrl, uint8_t seq, uint8_t ack, uint8_t session, const uint8_t *payload,
                      size_t plen);

#endif
