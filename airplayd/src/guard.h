/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Pairing guard (reviews A-W4, B-W2, B-W3, B-R2): every client of the hotspot knows the setup code 3939, so pairing alone does
 * not say which phone may use the receiver. The guard
 *   - binds new pairings to the phone wlcpd authenticated over Bluetooth/iAP2: pair-setup M1 is accepted only within
 *     pair_window_s after the Wi-Fi handover of the Bluetooth phone record (wifi_ts_ms, the time wlcpd answered 0x5703; the
 *     record's refreshed ts_ms does not keep the window open), from the address it names (ip=, else the hotspot client MAC mac=
 *     through the ARP table, else any client during the window), and at most GUARD_PAIR_PER_HANDOVER successful pair-setups per
 *     handover (the phone pairs again on the same Bluetooth link when a session failed before RECORD: car visit 2026-12-11);
 *   - limits pair-setup M1 (two 3072-bit exponentiations each) and pair-verify M1 per peer address and backs a peer off after its
 *     own failures (2, 4, 8 .. 60 s). The totals over all peers are only a high safety ceiling; a known peer (one that paired or
 *     verified in this run) is never held back by the total pair-verify ceiling or by other addresses' failures;
 *   - spaces the MFi chip calls of /auth-setup (about 1.5 s each, in the loop) at least auth_setup_gap_s apart per peer address.
 * All decisions are logged by the caller; nothing here writes files. */
#ifndef AP_GUARD_H
#define AP_GUARD_H
#include <stddef.h>
#include <stdint.h>

#include "wl_clock.h"

#define GUARD_PEERS 16
#define GUARD_WIN_NS 10000000000ull       /* rate window: 10 s */
#define GUARD_PAIR_PER_HANDOVER 3          /* successful pair-setups per Bluetooth handover */
#define GUARD_SETUP_PER_IP 3               /* pair-setup M1 per address and window */
#define GUARD_SETUP_TOTAL 12               /* safety ceiling over all peers (CPU), far above one phone's need */
#define GUARD_VERIFY_PER_IP 6
#define GUARD_VERIFY_TOTAL 40              /* safety ceiling over all peers; known peers are not counted against it */
#define GUARD_BACKOFF_MAX_S 60

enum { GUARD_SETUP = 0, GUARD_VERIFY = 1 };

typedef struct {
    uint32_t ip;
    uint64_t last_ns;
    uint64_t win_ns[2];
    unsigned win_n[2];
    unsigned fails;
    uint64_t block_until_ns;
    int known;                /* paired or verified in this run: kept in the table, not held by the totals */
    int auth_any;
    uint64_t last_auth_ns;    /* /auth-setup spacing of this address */
} guard_peer;

typedef struct {
    guard_peer p[GUARD_PEERS];
    uint64_t win_ns[2];
    unsigned win_n[2];
    unsigned auth_gap_s;
    char path[200];
    unsigned window_s;
    /* pairings per handover: the handover time (wifi_ts_ms) of the last successful pair-setup and how many used it */
    uint64_t used_t, pending_t;
    unsigned used;
    /* the hotspot client's MAC for an IPv4 address (host order); 0 found. Default: the ARP table (guard_arp_mac). */
    int (*mac_of)(uint32_t ip, uint8_t mac[6]);
    /* CLOCK_MONOTONIC in ms (the clock of the record's t=); tests replace it */
    wl_clock clock;
} ap_guard;

void guard_init(ap_guard *g, const char *bt_phone_path, unsigned window_s, unsigned auth_gap_s);
/* 0: go on; otherwise the seconds the peer has to wait (>= 1) */
unsigned guard_rate(ap_guard *g, int kind, uint32_t ip, uint64_t now_ns);
void guard_failed(ap_guard *g, uint32_t ip, uint64_t now_ns);
void guard_succeeded(ap_guard *g, uint32_t ip);
/* pair-setup window: 0 allowed (*why NULL), -1 refused with *why (a fixed text without addresses). No path: always allowed. */
int guard_window(ap_guard *g, uint32_t ip, const char **why);
/* Settings app (D1, D3): the Bluetooth address of the phone at ip when the record names it, its Wi-Fi handover lies within
   window_s and the record is bound to ip (ip= equal, or mac= equal to ip's ARP entry); "AA:BB:CC:DD:EE:FF" in bt, 0. Anything else
   (no record, old handover, no binding): -1, bt "" (never a guess). */
int guard_phone_bt(ap_guard *g, uint32_t ip, char bt[18]);
/* a pair-setup finished: the current record is used up */
void guard_consume(ap_guard *g);
/* /auth-setup from ip: 0 the chip may be asked now (the time is taken), else the seconds this address has to wait */
unsigned guard_auth_setup(ap_guard *g, uint32_t ip, uint64_t now_ns);

/* parsed record (exposed for the tests) */
typedef struct {
    uint64_t t;
    uint64_t wifi_t; /* wifi_ts_ms: when wlcpd answered 0x5703 on this link; 0 = not yet (no pairing window) */
    int have_wifi_t;
    char key[112]; /* "bt|id" of the phone when the record names it, else "" */
    int have_ip, have_mac;
    uint32_t ip;
    uint8_t mac[6];
} guard_record;
/* 0 ok; -1 malformed. key=value tokens separated by blanks or line ends (wlcpd writes one line:
   "v=1 bt=.. id=.. ts_ms=.. [wifi_ts_ms=..] [mac=..]"): v=1 and the time (ts_ms= or t=, CLOCK_MONOTONIC ms) required; wifi_ts_ms
   (same clock) opens the pairing window; bt=, id= (dev=) name the phone ("-" = unknown); optional ip=, mac=; unknown keys
   ignored; at most 512 bytes */
int guard_parse_record(const char *text, size_t n, guard_record *r);
/* the ARP table entry of ip (host order) through the routing sysctl (NET_RT_FLAGS/RTF_LLINFO; BSD, macOS, QNX 6.5 io-pkt);
   0 found, -1 none or where the system has no routing sysctl. Tests replace it through ap_guard.mac_of. */
int guard_arp_mac(uint32_t ip, uint8_t mac[6]);
#endif
