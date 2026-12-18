/* SPDX-License-Identifier: GPL-3.0-or-later
 * The daemon side of the wireless CarPlay settings app (hmi/APP-DESIGN.md sections 2 and 3.2): wlcpd reads the user's settings,
 * keeps the map from Bluetooth phones to CarPlay pairings (phones), removes the pairing of a phone that was removed from the car's
 * Bluetooth (automatic forget, strict rules), decides which phone may get CarPlayStartSession (policy) and publishes one status
 * file with a heartbeat for the app.
 *
 * Files (every one versioned key=value lines, LF, first line v=1, unknown keys ignored, size-capped, written <path>.new +
 * rename; the ones in app_persist_dir with fsync):
 *   app_persist_dir/settings        read (writer: the app; GEM may write it). Absent = defaults = today's behaviour. Read only when
 *                                   app-state says it exists and its signature changed (or every 30 s while it exists); without a
 *                                   live guard: looked at every 30 s (inode, size, mtime, ctime), read on a change or every 60 s
 *   app_persist_dir/phones          written (only once a trusted list was seen or the file already exists), read by airplayd
 *   app_persist_dir/forget.pending  appended when airplayd does not run (its pid file + kill 0); airplayd claims it at its next
 *                                   start (renamed to forget.pending.work); a pairing whose phone is seen again is taken out
 *   app_persist_dir/bt-last-phone   removed when it holds a forgotten phone (the bridge library's file)
 *   app_persist_dir/RECEIVER_DISABLED  looked at only without a live guard (every 30 s); else app-state says it
 *   app_persist_dir/BT_DELETE_WATCH_OFF  (GEM) looked at once a second only while a bt-deleted is to be accepted or a deletion
 *                                   mark / forget all waits: no bt-deleted is accepted and no mark is acted on while it exists
 *   app_ram_dir/status              written every second (heartbeat) and removed at a clean exit
 *   app_ram_dir/policy              written while only one phone is allowed, removed otherwise (airplayd reads it)
 *   app_ram_dir/bt-trusted          read (writer: the HMI package wl): the car's Bluetooth trusted list
 *   app_ram_dir/peer-seen           read (writer: airplayd at each verified session SETUP)
 *   app_ram_dir/bt-deleted          read (writer: the HMI package wl): phones the user deleted in the car's Bluetooth menu (one,
 *                                   all, factory reset), confirmed by wl; their pairings go at once (still under 2.6 rules 4-6);
 *                                   delete all and the factory reset remove every CarPlay pairing ("forget all")
 *   app_ram_dir/bt-deleted.done     written: the (hmi, seq) of the last bt-deleted handled in this unit boot (a restart of
 *                                   wlcpd never handles one again, also when the phones file was not written)
 *   app_ram_dir/receiver-state, hmi/session, airplayd.err, wlcp-guard.err  read
 *   app_ram_dir/app-state           read (writer: wlcp-guard, rewritten when it changes): v=1, pid=<guard>, wireless=on|off,
 *                                   receiver=on|off (RECEIVER_DISABLED), settings=absent|ok|bad, sig=<the settings' signature>
 *   app_ram_dir/airplayd.pid        read: does the receiver run (kill 0)
 *   app_ram_dir/boot-id             created once per unit boot (RAM): the automatic forget needs misses from two boots
 * Nothing here blocks: the work runs at most once a second from the main loop, every read is a small file, the forget command
 * to airplayd is one UDP datagram whose answer is collected in later rounds. While a Bluetooth link is between accept and
 * 0x4301 (or the session link is being set up) nothing is written to flash: the phones file and forget.pending wait.
 *
 * Without a settings file and without a bt-trusted file nothing changes: no policy file, no phones file, no forget, every
 * phone allowed (the status file is the only new output, in RAM); with the guard's app-state there is then no flash I/O at all
 * in the loop. */
#ifndef WLCP_APP_H
#define WLCP_APP_H

#include <stddef.h>
#include <stdint.h>

#include "wlcp_conf.h"

#define WLCPD_VERSION "wlcpd 2026-11-22 app-1"

#define WLCP_SETTINGS_MAX 1024u /* larger: refused (E_SETTINGS, defaults) */
#define WLCP_TRUSTED_FILE_MAX 2048u
#define WLCP_TRUSTED_MAX 32u
#define WLCP_PHONES_MAX 16u     /* = airplayd's peer table */
#define WLCP_PHONES_FILE_MAX 4096u
#define WLCP_PEER_HEX_MAX 128u  /* PAIR_ID_MAX 64 bytes */
#define WLCP_PENDING_MAX 1024u
#define WLCP_FORGET_MISSES 3u   /* confirmed lists without the phone before its pairing goes (2.6 rule 3) */
#define WLCP_BT_FRESH_MS 15000u /* bt-phone is refreshed every 5 s while the link lives */
#define WLCP_SET_POLL_MS 30000u /* settings: read again at least this often while the file exists (with app-state); without a
                                   live guard: looked at this often */
#define WLCP_SET_REREAD_MS 60000u /* without a live guard: read again this often even when unchanged */
#define WLCP_BOOT_MAX 24u
#define WLCP_PEND_MEM 8u        /* pairings in forget.pending remembered with their phones (taken out when seen again) */
#define WLCP_PEND_BTS 4u
#define WLCP_STATUS_MAX 640u
#define WLCP_DELETED_FILE_MAX 2048u
#define WLCP_NAME_MAX 32u       /* pN.name: percent-encoded, at most this many bytes (whole escapes) */

/* ---- settings (2.1) ---- */
typedef struct {
    unsigned long seq;  /* 0 = none / defaults */
    int wireless;       /* 1 on (default), 0 off */
    int auto_connect;   /* 1 on, 0 off, -1 key absent (default: the marker stays GEM-managed) */
    int phones_default; /* 0 all (default), 1 default phone only */
    int hotspot_start;  /* 1 on (default), 0 off */
} wlcp_settings;
void wlcp_settings_defaults(wlcp_settings *s);
/* 0 ok; -1 malformed (s holds the defaults): the first physical line not exactly v=1, a line without '=', an empty key, a
   second v=, a known key with a bad value, any control character but the LF line end (TAB, CR, NUL...), more than
   WLCP_SETTINGS_MAX bytes. The guard's shell parser applies the same rules (test/fixtures/settings is shared by both tests). */
int wlcp_settings_parse(const char *buf, size_t n, wlcp_settings *s);

/* ---- Bluetooth address: colon, dash or 12 hex digits in -> "AA:BB:CC:DD:EE:FF"; 0 ok, -1 not an address ---- */
int wlcp_bt_norm(const char *in, char out[18]);
/* two normalized addresses name the same phone: equal, or one is the other in the reversed byte order (the factory HMI and the
   Bluetooth stack do not agree on the order; bt-last-phone is kept reversed) */
int wlcp_bt_same(const char *a, const char *b);

/* ---- bt-trusted (2.4) ---- */
typedef struct {
    char hmi[24];           /* HMI start id (digits) */
    unsigned long seq;
    int complete;
    int have_default;       /* default= names an address */
    char deflt[18];
    unsigned n;
    char t[WLCP_TRUSTED_MAX][18];
} wlcp_trusted;
/* 0 = a well-formed v=1 file (complete or not, any n); -1 otherwise (t zeroed) */
int wlcp_trusted_parse(const char *buf, size_t n, wlcp_trusted *t);
/* the list counts for automatic forget (2.6 rule 1, except "new"): complete=1 and n >= 1 */
int wlcp_trusted_confirmed(const wlcp_trusted *t);
int wlcp_trusted_has(const wlcp_trusted *t, const char *bt); /* either byte order (wlcp_bt_same) */

/* ---- phones (2.5) ---- */
typedef struct {
    char bt[18];
    char peer[WLCP_PEER_HEX_MAX + 1]; /* lower-case hex, "" = no CarPlay pairing seen yet */
    unsigned miss;                    /* confirmed lists without this phone */
    char miss0[24];                   /* hmi of the first counted miss, "" = none */
    char miss0boot[WLCP_BOOT_MAX];    /* unit boot (boot-id) of the first counted miss, "" = none */
    int listed;                       /* seen in a confirmed list at least once (only such a phone can miss) */
    int del;                          /* deleted in the car's Bluetooth menu (bt-deleted): due at once (pN.del=1) */
    unsigned long long del_at;        /* runtime only: CLOCK_MONOTONIC ms when marked (or read at start); an older peer-seen
                                         does not cancel */
    int del_gap;                      /* runtime only: seen without a Bluetooth link since marked; a link after that cancels */
    char name[WLCP_NAME_MAX + 1];     /* percent-encoded name from peer-seen, "" = none (pN.name, optional) */
} wlcp_phone;
typedef struct {
    unsigned n;
    wlcp_phone p[WLCP_PHONES_MAX];    /* oldest first */
    char lhmi[24];                    /* (hmi, seq) of the last counted list: a list is counted once, also across restarts */
    unsigned long lseq;
    char lboot[WLCP_BOOT_MAX];        /* the unit boot in which the last list was counted, "" = none */
    char boot[WLCP_BOOT_MAX];         /* this unit boot (runtime only, not in the file; "" = unknown: no list is counted) */
    char dhmi[24];                    /* (hmi, seq) of the last bt-deleted handled, "" = none (dhmi=, dseq=; optional) */
    unsigned long dseq;
    int fall;                         /* delete all / Bluetooth factory reset handled, every CarPlay pairing still to go (fall=1;
                                         optional): "forget all" at the next idle second (2.6) */
    int del_hold;                     /* runtime only (BT_DELETE_WATCH_OFF): del and fall are kept but not acted on; a phone
                                         marked deleted is due only by the slow path */
} wlcp_phones;
int wlcp_phones_parse(const char *buf, size_t n, wlcp_phones *ph); /* 0 ok; -1 malformed (ph empty) */
/* the file text; length, or -1 when cap is too small (the optional pN.name lines are left out when only that makes it fit) */
int wlcp_phones_format(const wlcp_phones *ph, char *buf, size_t cap);
int wlcp_phones_find(const wlcp_phones *ph, const char *bt); /* index or -1 */
/* a phone on a link: entry added when missing (a full table replaces the oldest entry without a pairing; none: -1), misses
   cleared; listed is set when the current confirmed list (or NULL) shows it. 1 changed, 0 unchanged, -1 not added */
int wlcp_phones_seen(wlcp_phones *ph, const char *bt, const wlcp_trusted *cur);
/* one confirmed list (2.6 rules 1-2): counted only when its (hmi, seq) is new and this unit boot is known (ph->boot); 1 counted,
   0 not (old, unconfirmed, no boot id). A miss records the HMI start and the unit boot of the first one; lboot = this boot */
int wlcp_phones_count_list(wlcp_phones *ph, const wlcp_trusted *t);
/* due: deleted in the car's Bluetooth menu (del: the immediate path, a confirmed user deletion; it deliberately gives up the
   rule below that the HMI writer alone cannot make a phone due), or 2.6 rule 3: at least WLCP_FORGET_MISSES misses, the first
   one in another HMI start AND in another unit boot than the last counted list (the HMI writer alone cannot make a phone due
   on the slow path: the boot id is wlcpd's own, made once per boot in RAM) */
int wlcp_phone_due(const wlcp_phones *ph, unsigned i);
void wlcp_phones_drop(wlcp_phones *ph, unsigned i);

/* the next forget step (2.6 rules 4 and 5); busy = Bluetooth addresses with a link now (n_busy), any_session / cable: a CarPlay
   session runs / the cable has the unit (then nothing at all is done). */
enum { WLCP_FG_NONE = 0, WLCP_FG_DROP, WLCP_FG_FORGET };
typedef struct {
    int kind;
    unsigned idx;                           /* DROP: the entry without a pairing */
    char peer[WLCP_PEER_HEX_MAX + 1];       /* FORGET: the pairing; every entry naming it is due */
} wlcp_fg_action;
void wlcp_forget_pick(const wlcp_phones *ph, const char *const *busy, unsigned n_busy, int any_session, int cable,
                      wlcp_fg_action *a);

/* ---- bt-deleted (2.6, immediate path) ---- */
enum { WLCP_DEL_ONE = 1, WLCP_DEL_ALL, WLCP_DEL_FACTORY };
typedef struct {
    char hmi[24];
    unsigned long seq;
    int why;                /* WLCP_DEL_* */
    unsigned n;
    char t[WLCP_TRUSTED_MAX][18];
} wlcp_deleted;
/* 0 = a well-formed file: first line v=1, hmi (digits), seq, why=one|all|factory, n 1..32 (why=one: exactly 1) and exactly
   t0..t(n-1), at most WLCP_DELETED_FILE_MAX bytes; -1 otherwise (d zeroed) */
int wlcp_deleted_parse(const char *buf, size_t n, wlcp_deleted *d);
/* (hmi, seq) is not the one handled last: another HMI start, or a higher seq of the same start */
int wlcp_deleted_new(const wlcp_phones *ph, const wlcp_deleted *d);
/* the same against a remembered (hmi, seq) ("" = none): 1 new */
int wlcp_deleted_new_vs(const wlcp_deleted *d, const char *hmi, unsigned long seq);
/* HMI start a (digits) is older than b (digits): numerically smaller; 0 when either is "" */
int wlcp_hmi_older(const char *a, const char *b);
/* marks every entry whose address is listed (either byte order) as deleted; remembers (hmi, seq). Returns the entries newly
   marked */
unsigned wlcp_phones_mark_deleted(wlcp_phones *ph, const wlcp_deleted *d);

/* ---- peer-seen (2.7) ---- */
typedef struct {
    char peer[WLCP_PEER_HEX_MAX + 1];
    char bt[18];   /* "" = unknown */
    char name[96]; /* pct-encoded as written */
    unsigned long long ts_ms;
} wlcp_peer_seen;
int wlcp_peer_seen_parse(const char *buf, size_t n, wlcp_peer_seen *p); /* 0 ok, -1 malformed */

/* ---- policy (3.2 W3) ---- */
enum { WLCP_POL_REFUSE = 0, WLCP_POL_ALLOW = 1, WLCP_POL_ALLOW_NO_DEFAULT = 2, WLCP_POL_UNKNOWN = 3 };
/* wireless=off -> refuse; phones=all -> allow; no VERIFIED default phone -> allow (E_NO_DEFAULT); the phone's address unknown ->
   UNKNOWN (held for a short time, then allowed: wlcp_phase.c); else allow when bt is the default (either byte order). deflt =
   the default phone as seen on our own Bluetooth link (wlcp_default_verify), NULL or "" = none: locking everybody out is worse */
int wlcp_policy_allows(const wlcp_settings *s, const char *deflt, const char *bt);
/* the factory default phone counts only once it was seen on one of our own Bluetooth links: an entry of the phones map (which
   only our links fill) or an address of a link now (links[0..n), NULL entries skipped), in either byte order. 1 with that
   address (our form) in out, else 0 */
int wlcp_default_verify(const wlcp_phones *ph, const char *deflt, const char *const *links, unsigned n_links, char out[18]);

/* ---- status (2.2, 3.2 W4) ---- */
enum { WLCP_RX_NONE = 0, WLCP_RX_LISTENING, WLCP_RX_YIELDED, WLCP_RX_IDLE };
typedef struct {
    int wireless_off;       /* settings */
    int rx_disabled;        /* RECEIVER_DISABLED (GEM) */
    const char *guard_err;  /* wlcp-guard.err code (E_LATCHED, E_STUCK) or NULL */
    int rx;                 /* WLCP_RX_* from receiver-state (NONE: missing or its pid is gone) */
    int sess;               /* hmi/session: 0 none, 1 offered, 2 up */
    int bt_link;            /* the Bluetooth iAP2 link is open */
    int bt_recent;          /* bt-phone fresh (handover, Wi-Fi join) */
    int settings_bad;       /* E_SETTINGS */
    int no_default;         /* phones=default without a known default phone: E_NO_DEFAULT */
    const char *event_err;  /* the last event error (E_AUTH, E_MFI, E_POLICY, E_PHONE_GONE, airplayd's) or NULL */
} wlcp_status_in;
typedef struct {
    const char *state; /* off|waiting|connecting|connected|cable */
    const char *err;   /* code or "-" */
} wlcp_status_out;
void wlcp_status_state(const wlcp_status_in *in, wlcp_status_out *out);

/* percent-encode everything outside [A-Za-z0-9._~-]; "" -> "-". out gets at most cap-1 characters (whole escapes only) */
void wlcp_pct_encode(const char *in, char *out, size_t cap);

/* ---- the runtime (one per daemon) ---- */
typedef struct {
    int bt_link;      /* the Bluetooth bridge connection is open */
    const char *bt;   /* its phone's address ("" unknown) */
    int setup_busy;   /* a Bluetooth link between accept and 0x4301, or the session link being set up: no flash writes now */
} wlcp_app_live;

/* forget.pending as wlcpd remembers it: a pairing and the phones that named it (to take it out when one is seen again) */
typedef struct {
    char peer[WLCP_PEER_HEX_MAX + 1];
    unsigned nbt;
    char bt[WLCP_PEND_BTS][18];
    int gone; /* seen again: to be taken out of the files */
    unsigned long long added_ms; /* CLOCK_MONOTONIC when put in (or read at start): an older peer-seen does not count */
} wlcp_pend_ent;

typedef struct wlcp_app {
    const wlcp_conf *conf;
    int on;
    char p_settings[200], p_phones[200], p_pending[200], p_pendwork[200], p_lastphone[200], p_rxoff[200];
    char p_status[200], p_policy[200], p_trusted[200], p_seen[200], p_rxstate[200], p_session[200], p_aperr[200], p_gerr[200];
    char p_appstate[200], p_appid[200], p_bootid[200], p_deleted[200], p_deldone[200], p_bdwoff[200];
    int started;
    uint32_t last_tick;
    unsigned long tick_n;     /* ticks done (once a second) */
    unsigned long bdw_look;   /* the tick in which BT_DELETE_WATCH_OFF was looked at last */
    int bdw_off;              /* BT_DELETE_WATCH_OFF as looked at last: the immediate path is held */
    unsigned long persist_io; /* stat/open/unlink/rename on app_persist_dir in the loop (a test counts it) */
    char boot[WLCP_BOOT_MAX];  /* this unit boot (boot-id), "" = unknown */
    /* app-state of the guard (RAM) */
    int as_ok;               /* the file is there, well-formed, its guard lives */
    int as_wireless, as_rx_off, as_settings; /* as_settings: 0 absent, 1 ok, 2 bad */
    char as_sig[96];
    /* settings */
    wlcp_settings set;
    int set_bad, set_have, set_init;
    unsigned long long set_sig[4];
    char set_assig[96];      /* the app-state signature of the last read */
    uint32_t set_read_at, set_look_at;
    int rx_off_seen;         /* RECEIVER_DISABLED as looked at without a guard */
    unsigned long long set_bad_at;
    /* trusted list */
    wlcp_trusted tr;
    int tr_ok;
    unsigned long long tr_sig[4];
    char tr_loghmi[24];
    unsigned long tr_logseq;
    int tr_logged;
    /* phones */
    wlcp_phones ph;
    int ph_on, ph_dirty, ph_full_warned, ph_warned;
    uint32_t ph_retry_at;
    /* the verified default phone (wlcp_default_verify) */
    int def_ok;
    char def_bt[18];
    /* peer-seen */
    unsigned long long seen_sig[4];
    int seen_init;
    char ps_cand_peer[WLCP_PEER_HEX_MAX + 1], ps_cand_bt[18]; /* a mapping seen once without a link to back it */
    /* bt-deleted */
    unsigned long long del_sig[4];
    int del_init;
    int del_base_set;        /* the trusted list current when phones were marked deleted (a later list showing one cancels) */
    char del_base_hmi[24];
    unsigned long del_base_seq;
    char dd_hmi[24];         /* the last bt-deleted handled in this unit boot (RAM: bt-deleted.done), "" = none */
    unsigned long dd_seq;
    int dd_dirty, dd_warned; /* bt-deleted.done still to be written */
    char hmi_cur[24];        /* the newest HMI start seen in this boot (bt-trusted, bt-deleted.done); "" = unknown */
    unsigned long long fa_at; /* forget all (ph.fall or an all=1 in forget.pending): CLOCK_MONOTONIC ms of the event */
    int fa_gap;              /* no Bluetooth link was seen since then: a link after that cancels it */
    unsigned long long ps_cand_ts;
    /* forget.pending */
    unsigned pend_n;
    wlcp_pend_ent pend[WLCP_PEND_MEM];
    int pend_dirty, pend_warned, pend_work_wait;
    int pend_all, pend_all_gone; /* an all=1 line in forget.pending (ours); a phone seen again since: taken out */
    /* the forget in flight */
    int fg_sock, fg_wait;
    char fg_peer[WLCP_PEER_HEX_MAX + 1];
    int fg_all;              /* the request in flight is "forget all" */
    uint32_t fg_sent_at, fg_next_at;
    int fg_warned;
    unsigned long n_forgot, n_dropped;
    /* policy file */
    char pol_written[24]; /* "" = no file */
    int pol_bad;
    unsigned long long nodef_at, idle_at;
    /* errors */
    char ev_err[24];
    unsigned long long ev_ts;
    unsigned long long ext_ts[2]; /* airplayd.err, wlcp-guard.err: ts as read */
    char ext_code[2][24];
    /* status */
    unsigned long hb;
    int st_warned;
    char last_state[16];
} wlcp_app;

void wlcp_app_init(wlcp_app *a, const wlcp_conf *c);
/* every main-loop round; does its work at most once per second */
void wlcp_app_tick(wlcp_app *a, uint32_t now, const wlcp_app_live *live);
/* the 0x4301 decision for a Bluetooth phone (wlcp_env.policy): 1 allowed, 0 refused (E_POLICY), 2 the phone's address is not
   known (the caller holds it for WLCP_POLICY_UNKNOWN_MS, then allows it) */
int wlcp_app_policy(wlcp_app *a, const char *bt, uint32_t now);
/* an event error of wlcpd itself (wlcp_env.note) */
void wlcp_app_note(wlcp_app *a, const char *code, uint32_t now);
/* clean exit: status removed (the guard takes over), socket closed */
void wlcp_app_stop(wlcp_app *a);

/* small file I/O shared with the tests: write <path>.new (mode), fsync when asked, rename; 0 ok */
int wlcp_app_write_file(const char *path, const char *data, size_t n, unsigned mode, int do_fsync);
/* 1 read (n bytes, NUL-terminated, cap-1 at most; *over = the file is larger), 0 missing, -1 error */
int wlcp_app_read_file(const char *path, char *buf, size_t cap, size_t *n, int *over);
/* airplayd's session file (airplayd/IPC.md "Session file"): 2 a session with RECORD (state=up), 1 a session without (offered), id
   (at most cap-1 characters) set for both; 0 no session (file missing, or the hint-only file without id/state); -1 unreadable or
   malformed (the caller keeps what it knew) */
int wlcp_ap_session_read(const char *path, char *id, size_t cap);

#endif
