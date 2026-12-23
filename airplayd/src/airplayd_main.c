/* SPDX-License-Identifier: GPL-3.0-or-later
 * airplayd: our own wireless CarPlay receiver (route B). Milestone 1: pairing, encrypted control channel, /info, SETUP, RECORD,
 * TEARDOWN, /feedback, /command, timing client and event channel. Milestone 2 (media.h): main screen to the video sink, alt
 * screen into the ring of its consumer, audio relays and the microphone, the phone's modes, the HMI session file and its requests, and the
 * input commands of the loopback command port (ctl.h, IPC.md).
 *
 *   airplayd [-c CONFIG] [-n]
 *
 *   -c  config file (default /mnt/app/wlcp/airplayd.conf)
 *   -n  check the configuration and exit (the tuning overlay, tune_path, is not read then: it is applied only at a real start)
 *
 * The phone-facing sockets bind only the hotspot address (listen_if, resolved at start and every PRESENCE_CHECK_MS; nothing is
 * bound while it has none) and the cable wins (review A-K1, IPC.md "Receiver state"): while a wired iPhone is present, every
 * control connection and session is closed and the control listener too; airplayd comes
 * back wired_quiet_s after the cable is gone. The state goes to receiver_state_path for wlcp-bonjour.
 *
 * One process; the main screen, the cluster and the audio streams run in threads of their own (media.h); one poll() loop: the control listener, up to max_conns control connections with their sessions
 * (timing, events, keep-alive, stream sockets), the loopback UDP command port (ctl_port) and the HMI wake-up port
 * (hmi_nudge_port), and with iap2_session the in-session iAP2 link to wlcpd (iaps.h). SIGTERM / SIGINT end the loop: the decoder is released, the ring owner given back, the session file and the
 * pid file removed. The log never holds keys, seeds, identifiers, phone names or full addresses (peers are written as x.x.x.N). */
#include <stddef.h> /* first: QNX <signal.h> breaks a later <stddef.h> */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>

#include "ap_conf.h"
#include "ap_ident.h"
#include "ap_net.h"
#include "appfiles.h"
#include "ctl.h"
#include "ctrl_conn.h"
#include "guard.h"
#include "iaps.h"
#include "info.h"
#include "media.h"
#include "pcrypto.h"
#include "presence.h"
#include "wl_clock.h"
#include "wl_file.h"
#include "wlcp_log.h"

#ifdef __QNX__
#include "mfi_signer.h"
#endif

#define MAX_CONNS 4
#define E_CONFIG 2
#define E_RUNTIME 3
#define E_STUCK MEDIA_EXIT_STUCK /* 4: a media thread stuck (media.h stage 2); the supervisor restarts airplayd */

static volatile sig_atomic_t g_stop;
static void on_term(int sig)
{
    (void)sig;
    g_stop = 1;
}

static ap_conf g_conf;
static ap_ident g_ident;
static ap_env g_env;
static ctrl_conn g_conns[MAX_CONNS];
static int g_ctl = -1, g_nudge = -1;
static ap_media g_media;
static ap_ctl g_ctlst;
static ap_guard g_guard;
static iaps_link g_iaps; /* the in-session iAP2 link to wlcpd (iap2_session = yes) */
static ap_callbacks g_cbs; /* media's callbacks, plus session_closed for the iAP2 link */
/* the control listener and the receiver state (presence.h) */
enum { RX_IDLE, RX_LISTENING, RX_YIELDED };
static const char *const RX_NAME[] = {"idle", "listening", "yielded"};
static int g_rx = RX_IDLE, g_lfd = -1, g_yield_kind, g_idle_logged;
static uint64_t g_next_check, g_cable_gone_ns;
/* after an HMI disconnect: control connections from that phone are refused until this time */
static uint32_t g_hold_ip;
static uint64_t g_hold_until_ns;

/* ---- test signer (host tests only, test_hooks = yes): a fixed certificate and signature = digest bytes xor 0x5a, 128 bytes ---- */
static const char FAKE_CERT[] = "airplayd fake MFi certificate (host tests only)";
static int fake_cert(void *ctx, uint8_t *cert, size_t cap, size_t *len)
{
    (void)ctx;
    if (cap < sizeof FAKE_CERT - 1)
        return -1;
    memcpy(cert, FAKE_CERT, sizeof FAKE_CERT - 1);
    *len = sizeof FAKE_CERT - 1;
    return 0;
}
static int fake_sign(void *ctx, const uint8_t *dig, size_t dlen, uint8_t *sig, size_t cap, size_t *slen)
{
    size_t i;
    (void)ctx;
    if (cap < 128 || !dlen)
        return -1;
    for (i = 0; i < 128; i++)
        sig[i] = (uint8_t)(dig[i % dlen] ^ 0x5a);
    *slen = 128;
    return 0;
}
static int major_2(void *ctx)
{
    (void)ctx;
    return 2;
}

#ifdef __QNX__
/* MFi coprocessor of the unit through wlcpd's signer (protocol 2.0: SHA-1 digest, 128-byte RSA signature).
   The chip needs about 1.5 s per signature and the loop blocks meanwhile: /auth-setup runs only after pair-verify, once per
   connection and at most once per auth_setup_gap_s (ctrl_conn.h, guard.h). The certificate is read once (cert_cached). */
static mfi_signer g_mfi;
static int mfi_cert_cb(void *ctx, uint8_t *cert, size_t cap, size_t *len) { return mfi_get_certificate(ctx, cert, cap, len); }
static int mfi_sign_cb(void *ctx, const uint8_t *d, size_t dl, uint8_t *sig, size_t cap, size_t *sl)
{
    return mfi_sign(ctx, d, dl, sig, cap, sl);
}
#endif

/* ---- the signer's certificate, read from the chip once and kept (it does not change) ---- */
static auth_setup_signer g_chip;
static uint8_t g_cert[2048];
static size_t g_cert_len;
static int cert_cached(void *ctx, uint8_t *cert, size_t cap, size_t *len)
{
    (void)ctx;
    if (!g_cert_len) {
        size_t n = 0;
        if (g_chip.certificate(g_chip.ctx, g_cert, sizeof g_cert, &n) || !n || n > sizeof g_cert)
            return -1;
        g_cert_len = n;
    }
    if (cap < g_cert_len)
        return -1;
    memcpy(cert, g_cert, g_cert_len);
    *len = g_cert_len;
    return 0;
}
/* The certificate does not change, so it is read ahead once while listening with no phone (mfi_cert_prefetch): the first
   /auth-setup then only signs. The chip blocks the loop meanwhile (bounded by the signer's budget), which is why it happens only
   with no connection open. Only the read is moved; what /auth-setup sends and signs is unchanged. */
static int g_cert_tried;
static void cert_prefetch(void)
{
    uint8_t tmp[sizeof g_cert];
    size_t n = 0;
    uint64_t t0;
    if (g_cert_tried || g_cert_len || !g_conf.mfi_cert_prefetch || !g_env.signer || !g_chip.certificate)
        return;
    g_cert_tried = 1;
    t0 = ap_now_ns();
    if (cert_cached(NULL, tmp, sizeof tmp, &n) == 0)
        wlcp_log(WL_INFO, "auth signer: certificate read ahead (%u bytes, %llu ms)", (unsigned)n,
                 (unsigned long long)((ap_now_ns() - t0) / 1000000u));
    else
        wlcp_log(WL_WARN, "auth signer: certificate not read ahead (%llu ms): /auth-setup reads it",
                 (unsigned long long)((ap_now_ns() - t0) / 1000000u));
}
static int sign_through(void *ctx, const uint8_t *d, size_t dl, uint8_t *sig, size_t cap, size_t *sl)
{
    (void)ctx;
    return g_chip.sign(g_chip.ctx, d, dl, sig, cap, sl);
}
static int major_through(void *ctx)
{
    (void)ctx;
    return g_chip.protocol_major(g_chip.ctx);
}

/* ---- pid file ---- */
static int pid_write(const char *path)
{
    char buf[32];
    int fd, n;
    long old = 0;
    FILE *f = fopen(path, "r");
    if (f) {
        if (fscanf(f, "%ld", &old) == 1 && old > 0 && old != (long)getpid() && kill((pid_t)old, 0) == 0) {
            fclose(f);
            fprintf(stderr, "airplayd: already running (pid %ld)\n", old);
            return -1;
        }
        fclose(f);
    }
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -1;
    n = snprintf(buf, sizeof buf, "%ld\n", (long)getpid());
    if (write(fd, buf, (size_t)n) != n) {
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

/* ---- loopback command port (ctl.c, IPC.md): one command per datagram, answered ---- */
static ctrl_conn *active_conn(void)
{
    ctrl_conn *best = NULL;
    int i;
    for (i = 0; i < MAX_CONNS; i++) {
        ctrl_conn *c = &g_conns[i];
        if (c->used && !c->dead && c->sess.active && (!best || c->verified_ns > best->verified_ns))
            best = c;
    }
    return best;
}

static ap_session *active_session(void *ctx)
{
    ctrl_conn *c = active_conn();
    (void)ctx;
    return c ? &c->sess : NULL;
}

/* "forget PEER" from wlcpd (settings app, D2): the pairing goes from the table and the peers file (an empty file when it was the
   last one), every control connection verified with it ends (closed by the main loop after this round). pi, pk and ltsk stay. */
static const char *forget_hook(void *ctx, const char *peer)
{
    char hx[2 * PAIR_ID_MAX + 1];
    int i, k = ap_ident_forget(&g_ident, peer), ended = 0;
    (void)ctx;
    if (k < 0) {
        wlcp_log(WL_WARN, "%s", "forget: the peers file could not be rewritten: nothing removed");
        return "err peers file not written";
    }
    for (i = 0; i < MAX_CONNS; i++) {
        ctrl_conn *c = &g_conns[i];
        if (!c->used || c->dead || !c->verified)
            continue;
        ap_ident_hex(c->pv.peer_id, c->pv.peer_idlen, hx);
        if (!strcmp(hx, peer)) {
            c->dead = 1;
            ended++;
        }
    }
    memset(hx, 0, sizeof hx);
    if (k == 1) {
        wlcp_log(WL_INFO, "forget: that pairing is not stored (%u stored)", g_ident.npeers);
        return "err not found";
    }
    wlcp_log(WL_INFO, "forget: a pairing removed (the phone was removed from the car's Bluetooth), %u stored, %d connection(s) ended",
             g_ident.npeers, ended);
    return "ok";
}

/* "forget all" from wlcpd (delete-all / Bluetooth factory reset in the car): every pairing goes, every verified control connection
   ends. pi, pk and ltsk stay. */
static const char *forget_all_hook(void *ctx)
{
    int i, k = ap_ident_forget_all(&g_ident, NULL), ended = 0;
    (void)ctx;
    if (k < 0) {
        wlcp_log(WL_WARN, "%s", "forget all: the peers file could not be rewritten: nothing removed");
        return "err peers file not written";
    }
    for (i = 0; i < MAX_CONNS; i++) {
        ctrl_conn *c = &g_conns[i];
        if (!c->used || c->dead || !c->verified)
            continue;
        c->dead = 1;
        ended++;
    }
    wlcp_log(WL_INFO, "forget all: %d pairing(s) removed (the car's Bluetooth list was cleared), 0 stored, %d connection(s) ended", k, ended);
    return "ok";
}

static void log_stats(void);
static void stats_hook(void *ctx)
{
    (void)ctx;
    log_stats();
}

static void on_ctl(void *obj, int fd, short rev, uint64_t now)
{
    char buf[256], reply[256];
    struct sockaddr_in sa;
    socklen_t sl = sizeof sa;
    ssize_t n;
    const char *ans;
    (void)obj;
    (void)rev;
    n = recvfrom(fd, buf, sizeof buf - 1, 0, (struct sockaddr *)&sa, &sl);
    if (n <= 0 || ntohl(sa.sin_addr.s_addr) != 0x7f000001u)
        return;
    buf[n] = 0;
    {
        char first[16];
        int touch_down = !strncmp(buf, "touch down ", 11);
        snprintf(first, sizeof first, "%.*s", (int)strcspn(buf, " \r\n"), buf);
        ans = ctl_exec(&g_ctlst, buf, reply, sizeof reply);
        if (touch_down && !strcmp(ans, "ok"))
            media_note_touch_down(&g_media, now); /* statistics: touch_ms */
        if (!strcmp(first, "touch") || !strcmp(first, "knob") || !strcmp(first, "button")) /* input: queued and sent by now */
            media_note_input(&g_media, ap_now_ns() - now);
        /* input commands are frequent: debug level; the rest at info */
        wlcp_log(!strcmp(first, "touch") || !strcmp(first, "knob") ? WL_DEBUG : WL_INFO, "ctl: %s -> %.40s", first, ans);
    }
    sendto(fd, ans, strlen(ans), 0, (struct sockaddr *)&sa, sl);
}

/* ---- HMI wake-up (UDP 127.0.0.1:hmi_nudge_port, "WLHMI 1 <seq> <req> <id>"): read the request file now ---- */
static void on_nudge(void *obj, int fd, short rev, uint64_t now)
{
    char buf[128];
    struct sockaddr_in sa;
    socklen_t sl = sizeof sa;
    ssize_t n;
    (void)obj;
    (void)rev;
    n = recvfrom(fd, buf, sizeof buf, 0, (struct sockaddr *)&sa, &sl);
    if (n <= 0 || ntohl(sa.sin_addr.s_addr) != 0x7f000001u)
        return;
    media_hmi_poll(&g_media, now);
}

/* the HMI asked to disconnect: TEARDOWN the session and drop the control connection (at the end of this loop round); the
   phone's reconnects are refused for hmi_disconnect_hold_s */
static void hmi_disconnect(void *ctx, ap_session *ss)
{
    int i;
    (void)ctx;
    for (i = 0; i < MAX_CONNS; i++) {
        ctrl_conn *c = &g_conns[i];
        if (c->used && &c->sess == ss) {
            if (g_conf.hmi_disconnect_hold_s) {
                g_hold_ip = c->peer_ip;
                g_hold_until_ns = ap_now_ns() + (uint64_t)g_conf.hmi_disconnect_hold_s * 1000000000ull;
            }
            c->dead = 1;
            c->hmi_drop = 1; /* closed by the main loop after the poll callbacks of this round */
        }
    }
}

/* a media thread is stuck (media.h): that session's control connection ends at the end of this loop round, no hold */
static void end_session(void *ctx, ap_session *ss, const char *why)
{
    int i;
    (void)ctx;
    for (i = 0; i < MAX_CONNS; i++)
        if (g_conns[i].used && &g_conns[i].sess == ss && !g_conns[i].dead) {
            wlcp_log(WL_WARN, "control %s: session ended (%s)", g_conns[i].mask, why);
            g_conns[i].dead = 1;
        }
}

static int cb_in_call(void *ctx, const ap_session *ss) { return media_in_call(ctx, ss); }

static void cb_phone_command(void *ctx, ap_session *ss, const char *type, const bp_doc *d, bp_obj params)
{
    if (!strcmp(type, "iAPSendMessage")) {
        const uint8_t *p = NULL;
        size_t n = 0;
        /* params.data: raw iAP2 link bytes for wlcpd; empty or missing = nothing to do (answered 200 all the same) */
        if (bp_data(d, bp_dict_get(d, params, "data"), &p, &n) == BP_OK && n)
            iaps_from_phone(&g_iaps, ss, p, n, ap_now_ns());
        return;
    }
    media_phone_command(ctx, ss, type, d, params);
}

/* every closed session, active or not: the iAP2 link and the phone bytes it holds for that session go */
static void cb_session_closed(void *ctx, ap_session *ss)
{
    (void)ctx;
    iaps_session_end(&g_iaps, ss);
}

/* the session that may own the in-session iAP2 link: the active one, once it has RECORD and a keyed event channel */
static ap_session *iaps_ready_session(void)
{
    ap_session *s = active_session(NULL);
    return s && s->recorded && events_connected(&s->ev) ? s : NULL;
}

/* ---- control listener ---- */
static void on_listen(void *obj, int fd, short rev, uint64_t now)
{
    uint32_t ip;
    int i, c = net_accept(fd, &ip, NULL);
    char mask[20];
    (void)obj;
    (void)rev;
    if (c < 0)
        return;
    net_mask_ip(ip, mask);
    if (g_hold_until_ns && ip == g_hold_ip && now < g_hold_until_ns) {
        wlcp_log(WL_INFO, "control connection from %s refused (HMI disconnect, %llu s left)", mask,
                 (unsigned long long)((g_hold_until_ns - now) / 1000000000ull + 1));
        close(c);
        return;
    }
    for (i = 0; i < (int)g_conf.max_conns && i < MAX_CONNS; i++)
        if (!g_conns[i].used)
            break;
    if (i >= (int)g_conf.max_conns || i >= MAX_CONNS || ctrl_conn_open(&g_conns[i], &g_env, c, ip, now)) {
        wlcp_log(WL_WARN, "control connection from %s refused (no free slot)", mask);
        close(c);
        return;
    }
    wlcp_log(WL_INFO, "control connection from %s", mask);
}

/* A phone that reconnects while its old connection still lingers: the newest verified connection wins (the old session's
   sockets would otherwise keep fixed ports busy). */
static void retire_replaced(void)
{
    int i, j;
    for (j = 0; j < MAX_CONNS; j++) {
        const ctrl_conn *n = &g_conns[j];
        if (!n->used || n->dead || !n->verified)
            continue;
        for (i = 0; i < MAX_CONNS; i++) {
            ctrl_conn *o = &g_conns[i];
            if (i != j && o->used && !o->dead && o->peer_ip == n->peer_ip && o->opened_ns < n->opened_ns)
                ctrl_conn_close(o, "replaced by a newer connection from the same phone");
        }
    }
}

/* ---- the cable wins (presence.h, IPC.md "Receiver state") ---- */
static void close_all_conns(const char *why)
{
    int i;
    for (i = 0; i < MAX_CONNS; i++)
        ctrl_conn_close(&g_conns[i], why);
}

/* the state file as g_rx says. A failed write is tried again at every presence check: wlcp-bonjour and the supervisor would take
   the old state for the present one, for as long as the state does not change */
static int g_rx_unwritten;
static void rx_state_write(void)
{
    int bad = presence_write_state(g_conf.receiver_state_path, RX_NAME[g_rx], g_rx == RX_LISTENING ? g_env.bind_addr : NULL,
                                   g_conf.listen_port) != 0;
    if (bad && !g_rx_unwritten)
        wlcp_log(WL_WARN, "receiver state file not written (errno %d), tried again every %d ms", errno, PRESENCE_CHECK_MS);
    else if (!bad && g_rx_unwritten)
        wlcp_log(WL_INFO, "%s", "receiver state file written again");
    g_rx_unwritten = bad;
}

/* The supervisor (unit/wlcp-guard.sh) keys the 0x4301 gate file on these two log lines: "airplayd started: port N" only after
   a successful listen (again after every return), "airplayd stopped listening: <reason>" whenever the listener is closed. */
/* back from the cable (another receiver: the car opens iAP2 over Bluetooth again a few seconds after the wired session ended): when the
   receiver listens again after a yield, a request file for the bridge library, which opens the phone's iAP2 channel itself
   (client mode, only with BT_CLIENT_ON); wlcpd then sends CarPlayStartSession as on any Bluetooth link. v=1, ts_ms, .new+rename */
static int g_was_yielded;
static uint64_t g_reopen_due_ns; /* V5-9: a reopen request is due then (0 = none) */
static int g_reopen_page; /* the request may page the phone: its session was lost, neither the phone nor the user ended it */
static const char *g_reopen_again; /* the due request is another try of this one, which could not be made */
#define REOPEN_RETRY_MS 2000

static void reopen_cancel(void)
{
    g_reopen_due_ns = 0;
    g_reopen_page = 0;
    g_reopen_again = NULL;
}

/* A request that cannot be made is due again after REOPEN_RETRY_MS (reopen_tick), logged once. The receiver state comes first: the
   bridge library drops a request while the state file does not say listening. */
static void bt_reopen_request(const char *why)
{
    int waits = g_rx_unwritten;
    if (!g_conf.bt_reopen_path[0]) {
        reopen_cancel(); /* nowhere to write it: not due again every round */
        return;
    }
    if (waits || appf_request_write(g_conf.bt_reopen_path, ap_now_ns() / 1000000u, g_reopen_page)) {
        if (!g_reopen_again && waits)
            wlcp_log(WL_WARN, "receiver: %s, Bluetooth reopen request waits for the receiver state file", why);
        else if (!g_reopen_again)
            wlcp_log(WL_WARN, "receiver: %s, Bluetooth reopen request not written (errno %d), tried again every %d ms", why, errno,
                     REOPEN_RETRY_MS);
        g_reopen_again = why;
        g_reopen_due_ns = ap_now_ns() + REOPEN_RETRY_MS * 1000000ull;
        return;
    }
    wlcp_log(WL_INFO, "receiver: %s: Bluetooth reopen request written%s (the bridge library acts only with BT_CLIENT_ON)", why,
             g_reopen_page ? ", the phone may be paged" : "");
    reopen_cancel();
}

static int conns_used(void)
{
    int i, n = 0;
    for (i = 0; i < MAX_CONNS; i++)
        n += g_conns[i].used;
    return n;
}

/* V5-9 (visit 4: after a WL reset or a lost Wi-Fi the Bluetooth link of the phone stayed up, so the bridge library never tried
   again and CarPlay did not come back by itself): the request of the cable return, also after a wireless session ended while the
   receiver keeps listening, and once after the first listen of this process. Not after an HMI disconnect (the user asked for it).
   The bridge library accepts it only with BT_CLIENT_ON, the phone's link up and no iAP2 channel, at most one per 60 s. */
static void reopen_schedule(uint64_t now, const char *why)
{
    if (!g_conf.bt_reopen_after_session_s || g_reopen_due_ns)
        return;
    g_reopen_due_ns = now + (uint64_t)g_conf.bt_reopen_after_session_s * 1000000000ull;
    wlcp_log(WL_INFO, "receiver: %s: Bluetooth reopen request in %u s unless a phone connects first", why, g_conf.bt_reopen_after_session_s);
}

static void reopen_tick(uint64_t now)
{
    if (g_reopen_again && conns_used())
        reopen_cancel(); /* a phone is here: the late request is void, also when that phone has left again by the time it is due */
    if (!g_reopen_due_ns || now < g_reopen_due_ns)
        return;
    if (g_rx != RX_LISTENING || conns_used())
        reopen_cancel(); /* a phone came back by itself, or the cable took the receiver */
    else
        bt_reopen_request(g_reopen_again ? g_reopen_again : "no wireless session");
}

static int g_was_listening;
static void rx_state(int st, const char *why)
{
    if (st == RX_LISTENING && g_rx != RX_LISTENING)
        wlcp_log(WL_INFO, "airplayd started: port %u (listening on %s)", g_conf.listen_port,
                 g_conf.listen_addr[0] ? "the configured address" : g_conf.listen_if);
    else if (st != RX_LISTENING && g_rx == RX_LISTENING)
        wlcp_log(WL_INFO, "airplayd stopped listening: %s", why);
    if (st != g_rx)
        wlcp_log(WL_INFO, "receiver %s -> %s (%s)", RX_NAME[g_rx], RX_NAME[st], why);
    if (st == RX_YIELDED)
        g_was_yielded = 1;
    g_rx = st;
    rx_state_write();
    if (st == RX_LISTENING && g_was_yielded) { /* after the state file: the guard's receiver-ready follows it */
        g_was_yielded = 0;
        reopen_cancel();
        bt_reopen_request("back from the cable");
    } else if (st == RX_LISTENING && !g_was_listening)
        reopen_schedule(ap_now_ns(), "first listen of this run");
    if (st == RX_LISTENING)
        g_was_listening = 1;
    else
        reopen_cancel();
}

static void rx_unbind(const char *why)
{
    close_all_conns(why);
    if (g_lfd >= 0)
        close(g_lfd);
    g_lfd = -1;
    g_env.bind_addr[0] = 0;
}

/* heartbeat (IPC.md "Heartbeat"): "<counter>\n" via .new + rename every HB_MS from the main loop */
#define HB_MS 2000
static uint64_t g_hb_ns, g_hb_n;
static int g_hb_warned;
static void heartbeat(uint64_t now)
{
    char buf[32];
    int n, ok;
    if (!g_conf.heartbeat_path[0] || (g_hb_ns && wl_elapsed_ns(now, g_hb_ns) < (uint64_t)HB_MS * 1000000ull))
        return;
    g_hb_ns = now ? now : 1;
    g_hb_n++;
    n = snprintf(buf, sizeof buf, "%llu\n", (unsigned long long)g_hb_n);
    ok = wl_file_replace(g_conf.heartbeat_path, buf, (size_t)n, 0644, WL_FILE_NOSYNC) == 0;
    if (!ok && !g_hb_warned) {
        g_hb_warned = 1;
        wlcp_log(WL_WARN, "%s", "heartbeat file not written (the supervisor's hang watchdog will see no heartbeat)");
    } else if (ok)
        g_hb_warned = 0;
}

static int g_presence_thread, g_presence_stale;
/* wlcpd writes phone_gone_path (v=1, ts_ms=.., mac=<station>) when the station bound to the pairing window left the hotspot. A
   session ends at once (instead of after idle_timeout_s) only when that station is its phone: the SETUP macAddress of the session
   equals mac= (car 2026-11-22: wlcpd had bound a laptop on the hotspot and its leaving ended the phone's session). A file without
   mac= (older wlcpd) or a session without macAddress (no SETUP yet) ends the session as before. What the file holds at the start
   is old news; only a change counts. */
static void phone_gone_check(void)
{
    static char seen[128];
    static int init;
    char buf[128], mac[24];
    int fd, i;
    ssize_t n = 0;
    if (!g_conf.phone_gone_path[0])
        return;
    fd = open(g_conf.phone_gone_path, O_RDONLY);
    if (fd >= 0) {
        n = read(fd, buf, sizeof buf - 1);
        close(fd);
    }
    buf[n > 0 ? n : 0] = 0;
    if (!init || !strcmp(buf, seen)) {
        init = 1;
        memcpy(seen, buf, sizeof seen);
        return;
    }
    memcpy(seen, buf, sizeof seen);
    if (!buf[0])
        return;
    presence_gone_mac(buf, mac);
    for (i = 0; i < MAX_CONNS; i++) {
        if (!g_conns[i].used)
            continue;
        if (!presence_gone_match(mac, g_conns[i].sess.phone_mac)) {
            wlcp_log(WL_INFO, "control %s: a station left the hotspot, but not this session's phone (wlcpd phone-gone): kept",
                     g_conns[i].mask);
            continue;
        }
        wlcp_log(WL_INFO, "control %s: the phone left the hotspot (wlcpd phone-gone%s)", g_conns[i].mask,
                 mac[0] && g_conns[i].sess.phone_mac[0] ? ", its MAC" : "");
        ctrl_conn_close(&g_conns[i], "phone left the hotspot");
        if (!conns_used() && g_rx == RX_LISTENING)
            reopen_schedule(ap_now_ns(), "the phone left the hotspot");
    }
    memset(mac, 0, sizeof mac);
}

static void rx_check(uint64_t now)
{
    char addr[40];
    int kind;
    const char *want;
    if (g_presence_thread) { /* the checks run in presence.c's thread; a missing or old result keeps the state as it is */
        uint64_t age = 0;
        kind = presence_get(now, &age);
        if (kind == PRESENCE_WAIT)
            return;
        if (kind == PRESENCE_STALE) {
            if (!g_presence_stale)
                wlcp_log(WL_WARN, "receiver: the cable check has no result for %llu ms (a factory path blocks it): state kept",
                         (unsigned long long)(age / 1000000u));
            g_presence_stale = 1;
            return;
        }
        if (g_presence_stale)
            wlcp_log(WL_INFO, "%s", "receiver: the cable check answers again");
        g_presence_stale = 0;
        goto have_kind;
    }
    kind = presence_wired(&g_conf);
have_kind:
    if (kind) {
        g_cable_gone_ns = 0;
        if (g_rx != RX_YIELDED || kind != g_yield_kind) {
            if (g_rx != RX_YIELDED) {
                rx_unbind("the cable wins");
                /* the wired side opens the decoder, the cluster ring and the audio right after the state file says yielded */
                media_wait_released(&g_media, MEDIA_RELEASE_MS);
            }
            g_yield_kind = kind;
            rx_state(RX_YIELDED, presence_kind(kind));
        }
        return;
    }
    if (g_rx == RX_YIELDED) {
        /* the quiet counts from the first check that saw no wired iPhone */
        uint64_t need;
        int first = !g_cable_gone_ns;
        if (first)
            g_cable_gone_ns = now ? now : 1;
        need = g_cable_gone_ns + (uint64_t)g_conf.wired_quiet_s * 1000000000ull;
        if (first)
            wlcp_log(WL_INFO, "receiver: %s gone, back in %llu ms", presence_kind(g_yield_kind),
                     (unsigned long long)(wl_elapsed_ns(need, now) / 1000000u));
        if (now < need)
            return;
        g_cable_gone_ns = 0;
        g_yield_kind = 0;
        rx_state(RX_IDLE, "quiet period over");
    }
    if (g_conf.listen_addr[0]) {
        want = g_conf.listen_addr;
    } else if (!presence_if_addr(g_conf.listen_if, addr)) {
        want = addr;
    } else {
        if (g_rx == RX_LISTENING) {
            rx_unbind("hotspot address gone");
            rx_state(RX_IDLE, "no address on the hotspot interface");
        } else if (!g_idle_logged) {
            wlcp_log(WL_INFO, "receiver: %s has no IPv4 address yet, nothing bound", g_conf.listen_if);
            g_idle_logged = 1;
        }
        return;
    }
    if (g_rx == RX_LISTENING && !strcmp(want, g_env.bind_addr))
        return;
    if (g_rx == RX_LISTENING)
        rx_unbind("hotspot address changed");
    g_lfd = net_tcp_listen(want, g_conf.listen_port, 4, NULL);
    if (g_lfd < 0) {
        int e = errno;
        if (!g_idle_logged || g_rx != RX_IDLE)
            wlcp_log(WL_WARN, "receiver: cannot listen on port %u (errno %d), retried", g_conf.listen_port, e);
        g_idle_logged = 1;
        if (g_rx != RX_IDLE)
            rx_state(RX_IDLE, "listen failed");
        return;
    }
    g_idle_logged = 0;
    snprintf(g_env.bind_addr, sizeof g_env.bind_addr, "%s", want);
    rx_state(RX_LISTENING, g_conf.listen_addr[0] ? "configured address" : "hotspot address");
}

static void log_stats(void)
{
    int i, j;
    for (i = 0; i < MAX_CONNS; i++) {
        const ctrl_conn *c = &g_conns[i];
        if (!c->used)
            continue;
        wlcp_log(WL_INFO, "stats %s: %u requests, verified %s, session %s, feedback %u, events %u/%u, timing %u/%u %s", c->mask,
                 c->requests, c->verified ? "yes" : "no", c->sess.active ? (c->sess.recorded ? "recording" : "set up") : "none",
                 c->sess.feedbacks, c->sess.ev.replies, c->sess.ev.sent, c->sess.tc.received, c->sess.tc.sent,
                 c->sess.tc.synced ? "synced" : "not synced");
        for (j = 0; j < AP_MAX_STREAMS; j++) {
            const ap_stream *s = &c->sess.st[j];
            if (s->used)
                wlcp_log(WL_INFO, "stats   stream %u: %llu bytes, %llu packets, %llu records", s->type,
                         (unsigned long long)s->bytes, (unsigned long long)s->packets, (unsigned long long)s->records);
        }
    }
}

int main(int argc, char **argv)
{
    const char *conf_path = AP_DEFAULT_CONF;
    const char *overlay[4];
    int check_only = 0, i, nover = 0, stuck;
    char err[200];
    struct sigaction sa;
    static auth_setup_signer signer;
    static ap_pollset ps;
    uint64_t next_stats;

    /* descriptors inherited from the launcher (btstack's wrapper, the supervisor) are not ours: closed before anything is
       opened (review A-S1) */
    for (i = 3; i < 256; i++)
        close(i);
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-c") && i + 1 < argc)
            conf_path = argv[++i];
        else if (!strcmp(argv[i], "-o") && i + 1 < argc && nover < 4)
            overlay[nover++] = argv[++i]; /* the card's media switches: small files loaded after the config, in order */
        else if (!strcmp(argv[i], "-n"))
            check_only = 1;
        else {
            fprintf(stderr, "usage: airplayd [-c config] [-o overlay]... (at most 4) [-n]\n");
            return 1;
        }
    }
    ap_conf_defaults(&g_conf);
    if (ap_conf_load(&g_conf, conf_path, err, sizeof err)) {
        fprintf(stderr, "airplayd: configuration error: %s\n", err);
        return E_CONFIG;
    }
    for (i = 0; i < nover; i++)
        if (ap_conf_load(&g_conf, overlay[i], err, sizeof err)) {
            fprintf(stderr, "airplayd: overlay configuration error: %s\n", err);
            return E_CONFIG;
        }
    if (ap_conf_validate(&g_conf, err, sizeof err)) {
        fprintf(stderr, "airplayd: configuration error: %s\n", err);
        return E_CONFIG;
    }
    if (check_only) {
        printf("airplayd: configuration ok\n");
        return 0;
    }
    if (pcrypto_init()) {
        fprintf(stderr, "airplayd: crypto library init failed\n");
        return E_RUNTIME;
    }
    if (wlcp_log_open(g_conf.log_path, g_conf.log_cap_kb * 1024u, (int)g_conf.log_level, g_conf.log_floor_kb)) {
        fprintf(stderr, "airplayd: cannot open the log\n");
        return E_RUNTIME;
    }
    if (pid_write(g_conf.pid_path)) {
        wlcp_log(WL_ERROR, "%s", "pid file not written (another instance?), exiting");
        wlcp_log_close();
        return E_RUNTIME;
    }
    { /* before the tuning overlay, which may change some of its values */
        int sr = ap_conf_load_second(&g_conf, g_conf.second_screen_path, err, sizeof err);
        if (sr < 0)
            wlcp_log(WL_WARN, "second screen off: %s is damaged (%s)", g_conf.second_screen_path, err);
        else
            wlcp_log(WL_INFO, "second screen %s", g_conf.alt.enable ? "on" : sr ? "off (no file)" : "off");
    }
    if (g_conf.tune_path[0]) { /* tuning without a card: a whitelist of keys, a damaged file changes nothing */
        char ig[160], ap[400];
        int tr = ap_conf_load_tune(&g_conf, g_conf.tune_path, ig, sizeof ig, ap, sizeof ap, err, sizeof err);
        if (tr == 0)
            wlcp_log(WL_INFO, "tuning overlay applied: %s", ap[0] ? ap : "(no key)");
        if (tr == 0 && ig[0])
            wlcp_log(WL_WARN, "tuning overlay: keys not tunable there, ignored: %s", ig);
        if (tr < 0)
            wlcp_log(WL_WARN, "tuning overlay ignored, nothing of it applied (%s)", err);
    }
    if (ap_ident_load(&g_ident, g_conf.pi_file, g_conf.pk_file, g_conf.ltsk_file, g_conf.peers_file, err, sizeof err)) {
        wlcp_log(WL_ERROR, "identity: %s", err);
        unlink(g_conf.pid_path);
        wlcp_log_close();
        return E_RUNTIME;
    }
    if (g_conf.forget_pending_path[0]) /* pairings wlcpd removed while the receiver did not run */
        ap_ident_apply_pending(&g_ident, g_conf.forget_pending_path, g_conf.phones_path);
    memset(&signer, 0, sizeof signer);
    signer.certificate = cert_cached; /* every signer goes through the certificate cache */
    signer.sign = sign_through;
    signer.protocol_major = major_through;
    if (!strcmp(g_conf.auth_signer, "fake")) {
        g_chip.certificate = fake_cert;
        g_chip.sign = fake_sign;
        g_chip.protocol_major = major_2;
        g_env.signer = &signer;
        wlcp_log(WL_WARN, "%s", "auth_signer = fake: test signer, a real phone will refuse it");
    }
#ifdef __QNX__
    else if (!strcmp(g_conf.auth_signer, "mfi")) {
        mfi_dev dev;
        mfi_params mp;
        if (mfi_i2c_qnx_open_dev(&dev, g_conf.mfi_device, g_conf.mfi_addr)) {
            wlcp_log(WL_ERROR, "%s", "bad mfi_device");
            unlink(g_conf.pid_path);
            return E_CONFIG;
        }
        mfi_default_params(&mp);
        mfi_signer_init(&g_mfi, &dev, &mp);
        g_chip.ctx = &g_mfi;
        g_chip.certificate = mfi_cert_cb;
        g_chip.sign = mfi_sign_cb;
        g_chip.protocol_major = major_2; /* the unit's 2.0 chip */
        g_env.signer = &signer;
    }
#endif
    if (media_init(&g_media, &g_conf, err, sizeof err)) {
        wlcp_log(WL_ERROR, "media: %s", err);
        media_free(&g_media);
        unlink(g_conf.pid_path);
        wlcp_log_close();
        return E_RUNTIME;
    }
    g_media.disconnect = hmi_disconnect;
    g_media.end_session = end_session;
    g_env.conf = &g_conf;
    g_env.ident = &g_ident;
    g_env.hooks = ap_ident_hooks(&g_ident);
    g_cbs = *media_callbacks(&g_media);
    g_cbs.session_closed = cb_session_closed;
    g_env.cb = &g_cbs;
    iaps_init(&g_iaps, g_conf.iap2_session, g_conf.iap2_session_port);
    g_env.phone_command = cb_phone_command;
    g_env.in_call = cb_in_call;
    g_env.cmd_ctx = &g_media;
    guard_init(&g_guard, g_conf.bt_phone_path, g_conf.pair_window_s, g_conf.auth_setup_gap_s);
    g_env.guard = &g_guard;
    if (!g_conf.bt_phone_path[0])
        wlcp_log(WL_WARN, "%s", "bt_phone_path empty: pair-setup is not bound to the Bluetooth phone (host tests only)");
    g_ctlst.c = &g_conf;
    g_ctlst.m = &g_media;
    g_ctlst.active = active_session;
    g_ctlst.stats = stats_hook;
    g_ctlst.forget = forget_hook;
    g_ctlst.forget_all = forget_all_hook;

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGHUP, SIG_IGN);

    if (g_conf.ctl_port) {
        g_ctl = net_udp_bind("127.0.0.1", g_conf.ctl_port, NULL);
        if (g_ctl < 0)
            wlcp_log(WL_WARN, "ctl port %u not bound (errno %d): no local commands", g_conf.ctl_port, errno);
    }
    if (g_conf.hmi_nudge_port) {
        g_nudge = net_udp_bind("127.0.0.1", g_conf.hmi_nudge_port, NULL);
        if (g_nudge < 0)
            wlcp_log(WL_WARN, "HMI wake-up port %u not bound (errno %d): requests are read every 500 ms", g_conf.hmi_nudge_port, errno);
    }
    for (i = 0; i < MAX_CONNS; i++)
        g_conns[i].fd = -1;
    wlcp_log(WL_INFO, "airplayd running: control port %u, %u peers known, auth signer %s, %s display(s), video %s, audio %s, mic %s, "
             "cluster %s", g_conf.listen_port, g_ident.npeers, g_conf.auth_signer, g_conf.alt.enable ? "2" : "1", g_conf.video_backend,
             g_conf.audio_sink, g_conf.mic_source, g_conf.cluster_enable && g_conf.alt.enable ? "on" : "off");
    if (g_conf.iap2_session)
        wlcp_log(WL_INFO, "iAP2 session link on: wlcpd on TCP port %u, per session after RECORD", g_conf.iap2_session_port);
    heartbeat(ap_now_ns());
    rx_state(RX_IDLE, "start");
    g_presence_thread = presence_start(&g_conf) == 0;
    if (!g_presence_thread)
        wlcp_log(WL_WARN, "%s", "receiver: no thread for the cable check, it runs in the main loop");
    rx_check(ap_now_ns());
    g_next_check = ap_now_ns() + PRESENCE_CHECK_MS * 1000000ull;
    next_stats = ap_now_ns() + (uint64_t)g_conf.stats_interval_s * 1000000000ull;

    while (!g_stop) {
        uint64_t now = ap_now_ns();
        int timeout = 1000, k, r;
        pollset_reset(&ps);
        k = net_accept_pause_ms(); /* EMFILE/ENFILE: no listener is watched for a second (ap_net.h) */
        if (!k)
            pollset_add(&ps, g_lfd, POLLIN, on_listen, NULL); /* -1 (not listening) is skipped */
        else if (k < timeout)
            timeout = k;
        if (g_ctl >= 0)
            pollset_add(&ps, g_ctl, POLLIN, on_ctl, NULL);
        if (g_nudge >= 0)
            pollset_add(&ps, g_nudge, POLLIN, on_nudge, NULL);
        media_add_poll(&g_media, &ps); /* the media threads wake the loop (keyframe requests, log lines, queue room) */
        for (i = 0; i < MAX_CONNS; i++) {
            ctrl_conn_add_poll(&g_conns[i], &ps);
            k = ctrl_conn_timeout_ms(&g_conns[i], now);
            if (k >= 0 && k < timeout)
                timeout = k;
        }
        k = now >= g_next_check ? 0 : (int)((g_next_check - now) / 1000000u) + 1;
        if (k < timeout)
            timeout = k;
        k = media_timeout_ms(&g_media, now);
        if (k >= 0 && k < timeout)
            timeout = k;
        iaps_add_poll(&g_iaps, &ps);
        k = iaps_timeout_ms(&g_iaps, now);
        if (k >= 0 && k < timeout)
            timeout = k;
        if (ps.dropped)
            wlcp_log(WL_WARN, "poll set full, %d descriptors not watched", ps.dropped);
        r = poll(ps.pfd, (nfds_t)ps.n, timeout);
        now = ap_now_ns();
        if (r < 0 && errno != EINTR) {
            wlcp_log(WL_ERROR, "poll failed (errno %d)", errno);
            break;
        }
        for (k = 0; r > 0 && k < ps.n; k++)
            if (ps.pfd[k].revents)
                ps.fn[k](ps.obj[k], ps.pfd[k].fd, ps.pfd[k].revents, now);
        retire_replaced();
        heartbeat(now);
        media_tick(&g_media, now);
        {
            int before = conns_used(), hmi = 0, lost = 0;
            for (i = 0; i < MAX_CONNS; i++) {
                ctrl_conn_tick(&g_conns[i], now);
                if (g_conns[i].used && g_conns[i].dead) {
                    hmi |= g_conns[i].hmi_drop;
                    lost |= g_conns[i].lost;
                    ctrl_conn_close(&g_conns[i], g_conns[i].hmi_drop ? "HMI disconnect" : "connection ended");
                }
            }
            if (before && !conns_used() && !hmi && g_rx == RX_LISTENING) {
                reopen_schedule(now, lost ? "the wireless session was lost" : "the wireless session ended");
                g_reopen_page = lost && g_reopen_due_ns; /* its Bluetooth link is down since the session began: only a page brings it back */
            }
            reopen_tick(now);
            if (g_rx == RX_LISTENING && !conns_used())
                cert_prefetch();
        }
        iaps_tick(&g_iaps, iaps_ready_session(), now);
        if (now >= g_next_check) {
            phone_gone_check();
            rx_check(now);
            if (g_rx_unwritten)
                rx_state_write();
            g_next_check = now + PRESENCE_CHECK_MS * 1000000ull;
        }
        if (g_conf.stats_interval_s && now >= next_stats) {
            log_stats();
            next_stats = now + (uint64_t)g_conf.stats_interval_s * 1000000000ull;
        }
        media_note_loop(&g_media, ap_now_ns() - now); /* how long this round kept the loop from poll() */
        if (media_exit_code(&g_media))
            break;
    }
    if (g_rx == RX_LISTENING)
        wlcp_log(WL_INFO, "%s", "airplayd stopped listening: daemon stops");
    wlcp_log(WL_INFO, "%s", "airplayd stopping");
    stuck = media_exit_code(&g_media);
    iaps_close(&g_iaps, "daemon stops");
    media_shutdown(&g_media, stuck ? "media-thread-stuck" : g_stop ? "sigterm" : "error");
    for (i = 0; i < MAX_CONNS; i++)
        ctrl_conn_close(&g_conns[i], "daemon stops");
    if (g_lfd >= 0)
        close(g_lfd);
    g_lfd = -1;
    if (stuck) { /* nothing phone-facing is bound any more: said before the bounded stop of the threads (wlcp-bonjour withdraws) */
        wlcp_log(WL_INFO, "receiver %s -> idle (media thread stuck, restarting)", RX_NAME[g_rx]);
        g_rx = RX_IDLE;
        rx_state_write();
    }
    media_free(&g_media);
    if (g_conf.receiver_state_path[0])
        unlink(g_conf.receiver_state_path);
    if (g_conf.heartbeat_path[0])
        unlink(g_conf.heartbeat_path);
    if (g_ctl >= 0)
        close(g_ctl);
    if (g_nudge >= 0)
        close(g_nudge);
    unlink(g_conf.pid_path);
    if (stuck)
        wlcp_log(WL_ERROR, "airplayd exits with status %d (media thread stuck): the supervisor restarts it", E_STUCK);
    wlcp_log_close();
    return stuck ? E_STUCK : 0;
}
