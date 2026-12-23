/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The settings app's files on airplayd's side (hmi/APP-DESIGN.md 3.1, IPC.md "Settings app files"):
 *   D1 peer-seen   written at each verified session SETUP: which pairing (peer) a phone (bt) uses, for wlcpd's phones map
 *   D3 policy      wlcpd's allow=all|<bt>: a phone not allowed is refused at its session SETUP; no file = every phone
 *   D4 err file    the last error for the app (E_PAIR_REFUSED, E_UNKNOWN_PEER, E_SESSION_TIMEOUT, E_POLICY); removed at RECORD
 * Every file: key=value lines, first line v=1, written <path>.new + rename (RAM). Identifiers and names are never logged. */
#ifndef AP_APPFILES_H
#define AP_APPFILES_H
#include <stddef.h>
#include <stdint.h>

#define APPF_CAND_MAX 8

/* D1: v=1, peer=<hex>, bt=<AA:..|->, name=<percent-encoded>, ts_ms=<CLOCK_MONOTONIC ms>; mode 0600. 0 written. */
int appf_peer_seen_write(const char *path, const char *peer_hex, const char *bt, const char *name, uint64_t ts_ms);
/* a request for the bridge library in btstack (bt_release_path, bt_reopen_path): v=1, ts_ms; mode 0644. 0 written, -1 (errno) */
int appf_request_write(const char *path, uint64_t ts_ms, int page); /* page: also page=1 (bt-reopen: the phone may be called) */
/* D3: 0 no file or allow=all (every phone), 1 allow=<bt> in allow, -1 unreadable or malformed (treated as every phone) */
int appf_policy_read(const char *path, char allow[18]);
/* the Bluetooth addresses wlcpd's phones file gives for this pairing; how many were put in out (at most max) */
int appf_phones_bts(const char *path, const char *peer_hex, char out[][18], int max);
/* 1 when some line pN.peer= of the phones file names this pairing (no path or no file: 0) */
int appf_phones_names(const char *path, const char *peer_hex);
/* 1 when some pN.bt= line of the phones file is this address, in either byte order */
int appf_phones_has_bt(const char *path, const char *bt);
/* 1 when allow is one of the n candidates, in either byte order (AA:BB:CC:DD:EE:FF equals FF:EE:DD:CC:BB:AA) */
int appf_policy_allows(const char *allow, char cand[][18], int n);
/* a log line at most once per 60 s: 1 = log it now (*suppressed = how many were held back since the last one), 0 = held back */
#define APPF_RATE_NS 60000000000ull
typedef struct {
    int started;
    uint64_t last_ns;
    unsigned suppressed;
} appf_rate;
int appf_rate_ok(appf_rate *r, uint64_t now_ns, unsigned *suppressed);
/* D4: v=1, code=, ts_ms=, detail= (a word, no identifiers); the same code is rewritten at most once a second */
void appf_err_set(const char *path, const char *code, const char *detail, uint64_t ts_ms);
void appf_err_clear(const char *path);
/* percent-encode everything outside [A-Za-z0-9._~-]; "" -> "-" */
void appf_pct(const char *in, char *out, size_t cap);
#endif
