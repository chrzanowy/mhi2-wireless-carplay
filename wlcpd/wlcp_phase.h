/* SPDX-License-Identifier: GPL-3.0-or-later
 * Phase state machine of the Bluetooth phase of wireless CarPlay (stage-4 report section 4) for ONE phone link.
 * No sockets, no clock of its own, no files except through the env callbacks: bytes in, bytes out, `now` injected
 * (monotonic ms, uint32, wrap safe).
 *
 *   CLOSED -> LINK_SYNC -> IDENT_WAIT -> AUTH_WAIT -> WIFI_WAIT -> AVAIL_WAIT -> START_SENT -> HANDOVER -> CLOSED
 *
 * The message order inside the phases is not enforced (any message is dispatched in any phase after link-up); a phase only
 * advances when its goal is reached: IDENT_WAIT -> AUTH_WAIT when the phone accepted our identification (1D02), AUTH_WAIT ->
 * WIFI_WAIT when the phone reported authentication success (AA05), WIFI_WAIT -> AVAIL_WAIT when 0x5703 was sent, AVAIL_WAIT ->
 * START_SENT when CarPlayStartSession was sent (needs config + gate), START_SENT -> HANDOVER at once. A session asks to be
 * closed (wlcp_session_want_close) on: link dead, phase timeout, AA04, signer failure, identification rejected too often,
 * send failure, handover timeout. */
#ifndef WLCP_PHASE_H
#define WLCP_PHASE_H

#include <stddef.h>
#include <stdint.h>

#include "iap2_auth.h"
#include "iap2_ident.h"
#include "iap2_link.h"
#include "iap2_msg.h"
#include "wl_clock.h"
#include "wlcp_conf.h"
#include "wlcp_rg.h"

typedef enum {
    WP_CLOSED = 0,
    WP_LINK_SYNC,
    WP_IDENT_WAIT,
    WP_AUTH_WAIT,
    WP_WIFI_WAIT,
    WP_AVAIL_WAIT,
    WP_START_SENT,
    WP_HANDOVER
} wlcp_phase;

typedef struct {
    void *ctx;
    void (*tx)(void *ctx, const uint8_t *data, size_t len); /* bytes for the bridge */
    int (*gate_ready)(void *ctx);                           /* receiver-ready gate (NULL = never ready) */
    wl_clock uptime;                                        /* system uptime for the channel gate and the bt-phone file
                                                               timestamp (all zero = CLOCK_MONOTONIC, which counts from boot on QNX) */
    /* settings app (wlcp_app.h), both optional (NULL = as before): policy = may this phone (its Bluetooth address, "" while
       unknown) get CarPlayStartSession now (1 yes; 0 hold: asked again every 200 ms, the phone stays on Bluetooth; 2 its address
       is not known: held at most WLCP_POLICY_UNKNOWN_MS from the first such answer on this link, then sent); note = an error code
       for the status file (E_AUTH, E_MFI, E_PHONE_GONE) */
    int (*policy)(void *ctx, const char *bt);
    void (*note)(void *ctx, const char *code);
    /* airplayd's session file (wlcp_ap_session_read: 2 up = RECORD, 1 offered, 0 none, -1 unreadable; id filled for 1 and 2),
       read every WLCP_APS_POLL_MS while a Bluetooth link waits in HANDOVER (start_resend_on_session_end_ms); NULL = no watch */
    int (*ap_session)(void *ctx, char *id, size_t cap);
} wlcp_env;

#define WLCP_POLICY_UNKNOWN_MS 10000u /* a phone without a known Bluetooth address is held this long by the policy at most */
#define WLCP_SENDQ 16
#define WLCP_APS_POLL_MS 500u /* the AirPlay session watch in HANDOVER */
#define WLCP_APS_ID 40

/* Transport of a session. WLCP_TR_BT: the Bluetooth RFCOMM link through the bridge library (everything above). WLCP_TR_SESSION:
 * the second, complete iAP2 link the iPhone expects inside the running AirPlay session (research report "iAP2 inside the AirPlay
 * session", 2026-11-22), carried by airplayd. The same identification, authentication and 0x5702 -> 0x5703 answer as on
 * Bluetooth, but: we always start the link (detect bytes and SYN at once, SYN every 500 ms until the phone answers), Wi-Fi
 * (zero-ack) link values unless session_link_profile = bt, no limit on the phases after authentication, 0x5702 answered at once
 * (no hotspot channel gate: the phone is already on the hotspot), no 0x4301 (unless session_start_on_avail), no bt-phone file,
 * no pairing-window binding, no join or phone-gone watch; a detect sequence from the phone after link-up restarts the link on
 * the same connection (at most WLCP_SESSION_RESTARTS times); the state file session_state_path follows the link. */
enum { WLCP_TR_BT = 0, WLCP_TR_SESSION = 1 };
#define WLCP_SESSION_RESTARTS 30
#define WLCP_META_KINDS 7

typedef struct {
    const wlcp_conf *conf;
    int transport;           /* WLCP_TR_* (wlcp_session_set_transport), BT after init */
    unsigned restarts;       /* session link: restarts on a detect from the phone on this connection */
    int restart_pending;
    int state_written;       /* session link: the state file was written for this connection */
    int avail_noted;         /* session link: 0x4300 without a 0x4301 logged once */
    iap2_signer signer;
    wlcp_env env;
    iap2_link link;
    int link_live; /* link allocated */
    iap2_auth auth;
    wlcp_phase phase;
    uint64_t now, phase_at;
    wl_deadline limit;       /* the end of the time this phase may take; unarmed = no limit (keep_timeout_ms = 0) */
    wl_deadline auto_start;  /* link_start = auto: we send the SYN when the phone has not by then */
    wl_deadline gate_next;   /* CarPlayStartSession held: the next try (unarmed = at once) */
    /* hotspot channel watch (wifi_source=uaputl, wifi_chan_settle_ms > 0) */
    int chan_have, wifi_pending;
    int chan_off;        /* the watch gave up (channel unreadable WLCP_POLL_MAX_ERRS times in a row) for this link */
    unsigned chan_errs;  /* unreadable in a row (backoff) */
    unsigned chan_last;
    uint64_t chan_since, wifi_pending_at;
    wl_deadline chan_poll;
    const char *wifi_pending_what;
    /* hotspot join watch (wifi_source=uaputl, wifi_join_watch_ms > 0): the station count of the hotspot after the Wi-Fi reply */
    int join_on, join_have_base;
    unsigned join_base, join_errs; /* join_errs: unreadable station lists in a row (backoff, give-up) */
    uint64_t join_start;
    wl_deadline join_poll;
    /* the stations at the reference count (memory only, never logged), for the MAC binding of the pairing window */
    uint8_t join_macs[16][6];
    unsigned join_nmacs;
    int join_macs_ok;
    /* bt-phone identity file (wlcp_btphone.h) */
    int btp_on, btp_warned;
    wl_deadline btp_refresh;
    char phone_bt[18], phone_id[65]; /* "" = not known */
    int wifi_ts_have, mac_have;       /* wifi_ts_ms (first 0x5703 reply on this link) and the phone's hotspot MAC are known */
    uint64_t wifi_ts;
    uint8_t phone_mac[6];             /* memory and the 0600 bt-phone file only, never logged */
    /* phone-gone watch: outlives the Bluetooth link (the phone may close it once on Wi-Fi); the bound MAC is looked for in the station
       list every 2 x wifi_chan_poll_ms; missing in phone_gone_misses readable lists in a row -> phone_gone_path is written */
    int gone_on, gone_fired;          /* fired: the notice is out; seeing the MAC again re-arms it */
    uint8_t gone_mac[6];
    wl_deadline gone_poll;
    unsigned gone_miss, gone_errs;    /* misses in a row; unreadable lists in a row (backoff, disarm at GONE_MAX_ERRS) */
    unsigned gone_write_errs;         /* failed writes of the notice (given up at GONE_MAX_WRITE_ERRS until the MAC is seen again) */
    uint32_t gone_next;               /* after a run: the wait, counted from the caller's next clock reading */
    int we_sent_syn;
    int ident_ok, auth_ok, wifi_sent, avail_seen, start_sent;
    unsigned wifi_resends;
    int subs_sent;
    int subs_dropped;   /* the phone rejected the identification with the subscription ids: they are left out from then on */
    unsigned meta_n[WLCP_META_KINDS]; /* metadata updates per kind (meta_kind in wlcp_phase.c), logged as structure only */
    iap2_wifi_cfg rt_wifi; /* wifi_source=uaputl: last values read, wiped at close */
    int rt_have;
    /* CarPlayStartSession holds (observed in a working head-unit implementation): not while
     * a wired iPhone is present or was seen within start_wired_quiet_ms; through the channel gate of 0x5702; once more when the
     * watched channel moves after it was sent */
    int start_hold;           /* a start is wanted and being held */
    uint64_t start_hold_at;
    unsigned start_logged;    /* which hold reasons were logged in this hold (one line each) */
    int policy_held;          /* CarPlayStartSession held by the settings app's policy (logged once per link) */
    int policy_unk;           /* the policy did not know the phone's address: 1 holding since policy_unk_at, 2 let through */
    uint64_t policy_unk_at;
    int start_resend_pending, start_resent;
    const char *start_resend_why; /* "channel", "join" or "session": why the pending re-send */
    uint64_t start_sent_at;   /* the last 0x4301 sent */
    unsigned join_retries;    /* re-sends because no station joined or an AirPlay session ended without RECORD (start_join_retries
                                 per link, both together) */
    int joined;               /* a new hotspot station was seen after the Wi-Fi reply on this link, or an AirPlay session reached
                                 RECORD (aps_watch) */
    /* AirPlay session watch (car 2026-12-17: the phone on the hotspot before the Bluetooth handshake opened a session after 0x4301,
       never sent RECORD and closed it ~10 s later, the Bluetooth link still in HANDOVER): the session seen last and whether it had
       RECORD; an end without RECORD sends 0x4301 again start_resend_on_session_end_ms later (unless a new session came first) */
    char aps_id[WLCP_APS_ID]; /* "" = no session seen (or it ended) */
    int aps_up;               /* that session reached RECORD */
    wl_deadline aps_resend;   /* armed = a re-send follows then */
    unsigned aps_errs;        /* unreadable session files in a row (logged once) */
    wl_deadline aps_poll;
    uint64_t aps_end_at;
    unsigned start_chan;      /* channel in the last 0x4301 sent (0 = none / no wireless group) */
    int wired_seen;           /* kept across links: the quiet period outlives a Bluetooth reconnect */
    uint64_t wired_seen_at;
    uint8_t *sendq[WLCP_SENDQ]; /* control messages waiting for a free send window (4 outstanding packets with the Bluetooth profile) */
    size_t sendq_len[WLCP_SENDQ];
    unsigned sendq_head, sendq_cnt;
    int wireless_update; /* last 0x4E0D value, -1 none */
    unsigned ident_sent, ident_rejected, n_unhandled, n_updates;
    const char *close_reason;
    uint8_t link_seq;
    wlcp_rg *rg; /* session link: route guidance mailbox for the cluster (wlcp_session_set_rg), NULL = none */
} wlcp_session;

const char *wlcp_phase_name(wlcp_phase p);

void wlcp_session_init(wlcp_session *s, const wlcp_conf *c, const iap2_signer *signer, const wlcp_env *env);
/* WLCP_TR_BT (the default) or WLCP_TR_SESSION; call after init, before the first open. */
void wlcp_session_set_transport(wlcp_session *s, int transport);
/* Session link only: the route guidance mailbox (wlcp_rg.h) this session feeds. It is begun when 0x5200 goes out, fed with every
 * 0x5201/0x5202/0x5204, polled from wlcp_session_poll and ended by wlcp_session_close. NULL = none (the default). */
void wlcp_session_set_rg(wlcp_session *s, wlcp_rg *rg);
/* The bridge connected: a fresh link, fresh state. */
int wlcp_session_open(wlcp_session *s, uint8_t initial_seq, uint64_t now);
void wlcp_session_input(wlcp_session *s, const uint8_t *data, size_t n, uint64_t now);
/* Timers. Returns ms until the next deadline or -1 (nothing armed). */
int wlcp_session_poll(wlcp_session *s, uint64_t now);
/* The phone-gone watch, called every round whether a Bluetooth link is open or not; ms until it wants the next call, -1 = idle.
   One uaputl run (at most uaputl_timeout_ms) every 2 x wifi_chan_poll_ms; unreadable lists back off (doubling, at most 32 s) and
   GONE_MAX_ERRS of them in a row end the watch. */
int wlcp_gone_poll(wlcp_session *s, uint64_t now);
/* Hotspot channel history between sessions (Bluetooth session object, no link): reads the channel every wifi_chan_poll_ms until
 * the uptime rule holds and the channel was unchanged for wifi_chan_settle_ms once, then never again (sessions keep the history
 * up to date). Returns ms until the next call is due, -1 = nothing to do, -2 = it ran uaputl (call again with a fresh clock). */
int wlcp_chan_idle_poll(wlcp_session *s, uint64_t now);
/* The bridge closed (or the caller acted on want_close): back to CLOSED, link freed. */
void wlcp_session_close(wlcp_session *s, const char *why);
/* Non-NULL once the session wants the connection closed (reason text). */
const char *wlcp_session_want_close(const wlcp_session *s);
wlcp_phase wlcp_session_phase(const wlcp_session *s);

/* CarPlayStartSession (id from config, default 0x4301). With start_param lines in the config the message carries exactly those
 * parameters (the old raw mode); otherwise it is built from the start_* keys with the layout both LIVI and xcertplay use
 * (iap2_carplay.h). Returns length or -1. These two take the static values only: the session adds the runtime parts
 * (start_ip = auto, start_public_key_file, fresh uaputl values) at send time. */
int wlcp_build_start_session(const wlcp_conf *c, uint8_t *out, size_t cap);
/* With wifi_source=uaputl the wireless group uses rt (NULL = left out); otherwise rt is ignored. */
int wlcp_build_start_session_rt(const wlcp_conf *c, const iap2_wifi_cfg *rt, uint8_t *out, size_t cap);

#endif
