/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Based on LIVI by Lasse Heitgres (https://github.com/f-io/LIVI), GPL-3.0-or-later */
/* One control connection from the phone (TCP, the port in the Bonjour SRV record): RTSP/HTTP requests in clear until the
 * pair-verify M4 reply has been written, then every byte in both directions is framed and sealed (frame.h) with the Control
 * keys of the pair-verify secret. Request dispatch (LIVI stack/control.rs):
 *   OPTIONS, GET|POST /info, POST /pair-setup, /pair-verify                 allowed before pair-verify
 *   SETUP, RECORD, TEARDOWN, POST /feedback, POST /command, /auth-setup     after pair-verify only: before, 470
 * /auth-setup after pair-verify only (the phone's order, phone-carlinkit-airplay.md section 3: pair-setup, pair-verify, then the
 * 33-byte MFi exchange), once per connection and at most once per auth_setup_gap_s overall (guard.h; the chip blocks the loop
 * about 1.5 s); the certificate is read from the chip once and cached by the caller's signer (airplayd_main.c).
 * Pair-setup and pair-verify pass the pairing guard (guard.h): rate limits, backoff after failures, and pair-setup only in the
 * window after the Bluetooth handover of the phone wlcpd saw. A failed pair-setup or pair-verify step closes the connection
 * after its reply. Transient pair-setup (Flags 0x10) is refused with Error Unavailable: the phone does not use it for CarPlay
 * (Carlinkit capture: M1 without Flags, full M1-M6; luka-dev: no transient seen), and it would bypass the stored-peer rules.
 * A connection that is not verified within preverify_timeout_s is closed (it would hold one of the max_conns slots).
 *   anything else                                                            404
 * Real phone order (Carlinkit captures): pair-setup M1-M6 (first time), pair-verify M1-M4, /auth-setup, SETUP, (event channel
 * connects), GET /info, RECORD, then POST /feedback every ~2 s, /command from the phone, stream SETUPs. */
#ifndef AP_CTRL_CONN_H
#define AP_CTRL_CONN_H
#include <stddef.h>
#include <stdint.h>

#include "ap_conf.h"
#include "ap_ident.h"
#include "ap_net.h"
#include "authsetup.h"
#include "bplist.h"
#include "frame.h"
#include "guard.h"
#include "pair.h"
#include "setup.h"

typedef struct {
    const ap_conf *conf;
    ap_ident *ident;
    pair_hooks hooks;
    const auth_setup_signer *signer; /* NULL: /auth-setup answers 500 */
    const ap_callbacks *cb;
    /* commands the phone sends on the control channel (POST /command): its session, type and the params object */
    void (*phone_command)(void *ctx, ap_session *ss, const char *type, const bp_doc *d, bp_obj params);
    int (*in_call)(void *ctx, const ap_session *ss); /* a phone call is on in this session (NULL: never) */
    void *cmd_ctx;
    ap_guard *guard;      /* NULL: no limits (unit tests) */
    char bind_addr[40];   /* the address the phone-facing sockets bind (the hotspot address, set by the main loop) */
} ap_env;

typedef struct {
    int used, dead;
    int fd;
    uint32_t peer_ip;
    char mask[20];
    const ap_env *env;
    pair_setup ps;
    pair_verify pv;
    int verified, encrypted;
    frame_dir rd, wr;
    uint8_t *in, *plain, *out;
    size_t ilen, plen, olen, icap, pcap, ocap;
    ap_session sess;
    uint64_t opened_ns, last_rx_ns, verified_ns;
    uint64_t evclose_ns;   /* the phone-closed event channel (events.closed_by_phone_ns) seen by the gone check ... */
    unsigned evclose_sent; /* ... and the timing requests sent by then */
    unsigned requests, refused, not_found, errors, commands;
    int auth_done;  /* /auth-setup answered on this connection */
    int close_after; /* a pairing step failed: closed once its reply is out */
    int lost;       /* ended here because the phone went silent in a running session (it did not end or close it itself) */
    int hmi_drop;   /* the HMI asked to disconnect: the main loop closes it (never inside a poll callback) */
} ctrl_conn;

/* 0 ok (buffers allocated once per connection) */
int ctrl_conn_open(ctrl_conn *c, const ap_env *env, int fd, uint32_t ip, uint64_t now);
void ctrl_conn_close(ctrl_conn *c, const char *why);
/* Bytes from the socket (tests may call it directly). < 0: the connection must be closed. */
int ctrl_conn_input(ctrl_conn *c, const uint8_t *p, size_t n, uint64_t now);
void ctrl_conn_add_poll(ctrl_conn *c, ap_pollset *ps);
void ctrl_conn_tick(ctrl_conn *c, uint64_t now);
int ctrl_conn_timeout_ms(const ctrl_conn *c, uint64_t now);
#endif
