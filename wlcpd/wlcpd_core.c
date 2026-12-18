/* SPDX-License-Identifier: GPL-3.0-or-later
 * Bridge server and main loop of wlcpd. See wlcpd_core.h. One phone link at a time: the library inside the Bluetooth stack
 * connects to 127.0.0.1:57342 when the phone opens the RFCOMM channel and closes the connection when the channel closes;
 * raw bytes, no framing. A new connection while one is open replaces it (the old one is stale: the library closes a
 * connection before it opens the next one).
 *
 * Session link (session_port, default 0 = off; the card overlay sets 57343 together with airplayd's iap2_session = yes):
 * airplayd connects to bridge_addr:session_port after RECORD, once the AirPlay event channel is up, and closes the connection when the AirPlay session ends. One connection = one iAP2 link inside
 * the AirPlay session (raw iAP2 bytes both ways, no framing, as on the bridge port); it runs as a second, independent session
 * (wlcp_phase.h, WLCP_TR_SESSION) next to the Bluetooth one. Only loopback peers are accepted; a new connection replaces the
 * old one on this port. Everything runs in this one thread, so the MFi chip calls of the two sessions never overlap. A port
 * that cannot be bound is logged and tried again every SESSION_RELISTEN_MS; the Bluetooth side runs on regardless. */
#include "wlcpd_core.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "wlcp_app.h"
#include "wlcp_btphone.h"
#include "wlcp_log.h"
#include "wlcp_phase.h"
#include "wlcp_wifi_rt.h"

#define OUTBUF_MAX (64 * 1024)
#define SELECT_MAX_MS 500

void wlcpd_close_inherited_fds(void)
{
    int fd;
    for (fd = 3; fd < 256; fd++)
        close(fd);
}

/* ---------------- pid file ---------------- */

int wlcpd_pid_acquire(const char *path)
{
    int tries;
    for (tries = 0; tries < 3; tries++) {
        int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (fd >= 0) {
            char b[24];
            int n = snprintf(b, sizeof b, "%ld\n", (long)getpid());
            if (write(fd, b, (size_t)n) != n) {
                close(fd);
                unlink(path);
                return -1;
            }
            close(fd);
            return 0;
        }
        if (errno != EEXIST)
            return -1;
        {
            FILE *f = fopen(path, "r");
            long pid = 0;
            if (!f)
                continue;
            if (fscanf(f, "%ld", &pid) != 1)
                pid = 0;
            fclose(f);
            if (pid > 0 && pid != (long)getpid() && (kill((pid_t)pid, 0) == 0 || errno == EPERM))
                return 1; /* a live process owns it */
            unlink(path); /* stale (or unreadable) */
        }
    }
    return -1;
}

void wlcpd_pid_release(const char *path)
{
    FILE *f = fopen(path, "r");
    long pid = 0;
    if (!f)
        return;
    if (fscanf(f, "%ld", &pid) != 1)
        pid = 0;
    fclose(f);
    if (pid == (long)getpid())
        unlink(path);
}

/* ---------------- connection ---------------- */

static uint32_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

#define SESSION_RELISTEN_MS 10000
#define SESSION_TAG "session link: "
#define SESSION_READS_MAX 16 /* 64 KB per round */

typedef struct {
    wlcp_session *sess;
    const wlcp_conf *conf;
    int fd;
    uint8_t *out;
    size_t out_len, out_off;
    int overflow;
    int transport;   /* WLCP_TR_* */
    const char *tag; /* log tag while working for this connection (NULL = Bluetooth, untagged) */
    wlcp_app *app;   /* the settings app (policy, error notes) */
} conn;

static void conn_tx(void *ctx, const uint8_t *d, size_t n)
{
    conn *c = ctx;
    if (c->fd < 0)
        return;
    if (c->out_len - c->out_off + n > OUTBUF_MAX) {
        c->overflow = 1;
        return;
    }
    if (c->out_off && c->out_off == c->out_len)
        c->out_off = c->out_len = 0;
    if (c->out_len + n > OUTBUF_MAX) { /* compact */
        memmove(c->out, c->out + c->out_off, c->out_len - c->out_off);
        c->out_len -= c->out_off;
        c->out_off = 0;
    }
    memcpy(c->out + c->out_len, d, n);
    c->out_len += n;
}

static int gate_ready(void *ctx)
{
    const conn *c = ctx;
    struct stat st;
    return stat(c->conf->gate_file, &st) == 0;
}

static int policy_cb(void *ctx, const char *bt)
{
    const conn *c = ctx;
    return wlcp_app_policy(c->app, bt, mono_ms());
}

static void note_cb(void *ctx, const char *code)
{
    const conn *c = ctx;
    wlcp_app_note(c->app, code, mono_ms());
}

static int ap_session_cb(void *ctx, char *id, size_t cap)
{
    const conn *c = ctx;
    return wlcp_ap_session_read(c->conf->airplay_session_path, id, cap);
}

/* write what the socket takes; partial writes keep the rest queued */
static int flush_out(conn *c)
{
    while (c->out_off < c->out_len) {
        ssize_t w = write(c->fd, c->out + c->out_off, c->out_len - c->out_off);
        if (w > 0)
            c->out_off += (size_t)w;
        else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return 0;
        else if (w < 0 && errno == EINTR)
            continue;
        else
            return -1;
    }
    c->out_off = c->out_len = 0;
    return 0;
}

static void conn_drop(conn *c, const char *why)
{
    wlcp_log_set_tag(c->tag);
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
    if (c->sess->rg) /* ended here with a fresh clock (the session's own clock is the time of its last input) */
        wlcp_rg_end(c->sess->rg, mono_ms());
    wlcp_session_close(c->sess, why);
    c->out_off = c->out_len = 0;
    c->overflow = 0;
    wlcp_log(WL_INFO, "%sconnection closed: %s", c->transport == WLCP_TR_SESSION ? "" : "bridge ", why);
    wlcp_log_set_tag(NULL);
}

static int make_listener(const wlcp_conf *conf, unsigned port)
{
    struct sockaddr_in sa;
    int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    if (fd < 0)
        return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, conf->bridge_addr, &sa.sin_addr) != 1 || bind(fd, (struct sockaddr *)&sa, sizeof sa) ||
        listen(fd, 2) || fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK)) {
        close(fd);
        return -1;
    }
    return fd;
}

static uint8_t seq_source(void)
{
    static unsigned n;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint8_t)(ts.tv_nsec / 1000 + (long)getpid() + (long)(n++ * 37));
}

/* the peer of an accepted connection is a loopback address (127.0.0.0/8) */
static int peer_loopback(int fd)
{
    struct sockaddr_in sa;
    socklen_t sl = sizeof sa;
    memset(&sa, 0, sizeof sa);
    if (getpeername(fd, (struct sockaddr *)&sa, &sl) || sa.sin_family != AF_INET)
        return 0;
    return (ntohl(sa.sin_addr.s_addr) >> 24) == 127;
}

/* one round of a connection: timers before select (returns ms until the next deadline or -1), fd sets */
static int conn_prepare(conn *c, fd_set *rs, fd_set *ws, int *maxfd, int ms)
{
    int d;
    if (c->fd < 0)
        return ms;
    FD_SET(c->fd, rs);
    if (c->fd > *maxfd)
        *maxfd = c->fd;
    wlcp_log_set_tag(c->tag);
    d = wlcp_session_poll(c->sess, mono_ms());
    wlcp_log_set_tag(NULL);
    if (wlcp_session_want_close(c->sess)) {
        flush_out(c); /* best effort: the last message may still go out */
        conn_drop(c, wlcp_session_want_close(c->sess));
        return 0; /* the caller goes round again at once */
    }
    if (d >= 0 && d < ms)
        ms = d;
    if (c->out_off < c->out_len)
        FD_SET(c->fd, ws);
    return ms;
}

static void conn_accept(conn *c, int lfd, unsigned long *n_conn)
{
    int nfd = accept(lfd, NULL, NULL);
    if (nfd < 0)
        return;
    if (c->transport == WLCP_TR_SESSION && !peer_loopback(nfd)) {
        close(nfd);
        wlcp_log(WL_WARN, "session link: connection from a non-loopback address refused");
        return;
    }
    if (c->fd >= 0)
        conn_drop(c, "replaced by a new connection");
    fcntl(nfd, F_SETFL, fcntl(nfd, F_GETFL, 0) | O_NONBLOCK);
    c->fd = nfd;
    (*n_conn)++;
    wlcp_log_set_tag(c->tag);
    if (c->transport == WLCP_TR_SESSION)
        wlcp_log(WL_INFO, "connection #%lu accepted: airplayd opened the iAP2 link inside the AirPlay session", *n_conn);
    else
        wlcp_log(WL_INFO, "bridge connection #%lu accepted: the phone opened the RFCOMM channel", *n_conn);
    if (wlcp_session_open(c->sess, seq_source(), mono_ms())) {
        wlcp_log(WL_ERROR, "cannot start a session (out of memory)");
        wlcp_log_set_tag(NULL);
        conn_drop(c, "session start failed");
        return;
    }
    wlcp_log_set_tag(NULL);
}

static void conn_io(conn *c, fd_set *rs, uint8_t *rxbuf)
{
    /* the session link reads up to SESSION_READS_MAX chunks per round: airplayd closes the link when more than 256 KB of phone
       bytes wait for us; Bluetooth keeps one chunk per round as before */
    int k, rounds = c->transport == WLCP_TR_SESSION ? SESSION_READS_MAX : 1;
    for (k = 0; k < rounds && c->fd >= 0 && FD_ISSET(c->fd, rs); k++) {
        ssize_t n = read(c->fd, rxbuf, 4096);
        if (n > 0) {
            wlcp_log_set_tag(c->tag);
            wlcp_session_input(c->sess, rxbuf, (size_t)n, mono_ms());
            wlcp_log_set_tag(NULL);
            if (n < 4096 || wlcp_session_want_close(c->sess))
                break;
        } else {
            if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
                conn_drop(c, c->transport == WLCP_TR_SESSION ? "closed by airplayd (AirPlay session ended)"
                                                             : "closed by the bridge (RFCOMM channel closed)");
            break;
        }
    }
    if (c->fd >= 0) {
        if (c->overflow) {
            conn_drop(c, "output queue overflow (phone not reading)");
        } else if (flush_out(c)) {
            conn_drop(c, c->transport == WLCP_TR_SESSION ? "write error on the session link" : "write error on the bridge");
        }
    }
}

/* the release request file as airplayd writes it on disableBluetooth: v=1, ts_ms, .new + rename. 0 = written */
static int bt_release_write(const char *path, uint32_t now)
{
    char tmp[220], line[48];
    int fd, n, ok;
    if (snprintf(tmp, sizeof tmp, "%s.new", path) >= (int)sizeof tmp)
        return -1;
    n = snprintf(line, sizeof line, "v=1\nts_ms=%lu\n", (unsigned long)now);
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -1;
    ok = write(fd, line, (size_t)n) == n;
    if (close(fd) != 0)
        ok = 0;
    if (!ok || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* heartbeat for the guard's hang watchdog (as airplayd, IPC.md "Heartbeat"): "<counter>\n" via .new + rename every HB_MS */
#define HB_MS 2000u
static struct {
    uint32_t at;
    unsigned long n;
    int have, warned;
} g_hb;
static void heartbeat(const wlcp_conf *conf, uint32_t now)
{
    char tmp[220], buf[32];
    int fd, n, ok = 0;
    if (!conf->heartbeat_path[0] || (g_hb.have && (uint32_t)(now - g_hb.at) < HB_MS))
        return;
    g_hb.have = 1;
    g_hb.at = now;
    g_hb.n++;
    if (snprintf(tmp, sizeof tmp, "%s.new", conf->heartbeat_path) < (int)sizeof tmp) {
        n = snprintf(buf, sizeof buf, "%lu\n", g_hb.n);
        fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            ok = write(fd, buf, (size_t)n) == n;
            if (close(fd) != 0)
                ok = 0;
            if (!ok || rename(tmp, conf->heartbeat_path) != 0) {
                unlink(tmp);
                ok = 0;
            }
        }
    }
    if (!ok && !g_hb.warned) {
        g_hb.warned = 1;
        wlcp_log(WL_WARN, "%s", "heartbeat file not written (the guard's hang watchdog will see no heartbeat)");
    } else if (ok)
        g_hb.warned = 0;
}

/* the settings app writes nothing to the flash while a link is being set up, but at most this long per link (a phone that waits
   for the receiver gate, e.g. with wireless=off, may stay on Bluetooth for the whole drive) */
#define SETUP_QUIET_MAX_MS 60000u

int wlcpd_run(wlcp_conf *conf, const iap2_signer *signer, volatile sig_atomic_t *stop)
{
    wlcp_session sess, ssess;
    wlcp_env env, senv;
    static wlcp_app app;
    static wlcp_rg rg; /* the session link's route guidance mailbox for the cluster (66 KB: not on the stack) */
    conn c, sc;
    int lfd, slfd = -1, rc = WLCPD_OK, pidr;
    uint8_t *rxbuf;
    unsigned long n_conn = 0, n_sconn = 0, rel_conn = 0;
    uint32_t rel_at = 0;
    uint32_t relisten_at = 0;
    uint32_t bt_up_at = 0, s_up_at = 0; /* when the Bluetooth / session link came up (the settings app's quiet time) */

    if (wlcp_log_open(conf->log_path, conf->log_cap_kb * 1024u, conf->log_level, WLCP_LOG_FLOOR_KB)) {
        fprintf(stderr, "wlcpd: cannot open the log file (path unusable or not enough free space): refusing to run\n");
        return WLCPD_E_LOG;
    }
    wlcp_log_set_tag(NULL);
    wlcp_log_clear_secrets();
    wlcp_conf_register_secrets(conf);
    pidr = wlcpd_pid_acquire(conf->pid_path);
    if (pidr > 0) {
        wlcp_log(WL_ERROR, "another wlcpd instance is running (pid file), exiting");
        wlcp_log_close();
        return WLCPD_E_RUNNING;
    }
    if (pidr < 0) {
        wlcp_log(WL_ERROR, "cannot create the pid file, exiting");
        wlcp_log_close();
        return WLCPD_E_LOG;
    }
    wlcp_log(WL_INFO, "wlcpd starting, pid %ld", (long)getpid());
    wlcp_btphone_remove(conf->bt_phone_path); /* a file of a previous run must not look like a live phone */
    if (conf->session_state_path[0])
        unlink(conf->session_state_path); /* nor a session link of a previous run */
    wlcp_conf_log_summary(conf);
    wlcp_app_init(&app, conf);
    lfd = make_listener(conf, conf->bridge_port);
    if (lfd < 0) {
        wlcp_log(WL_ERROR, "cannot listen on the bridge port %u", conf->bridge_port);
        wlcpd_pid_release(conf->pid_path);
        wlcp_log_close();
        return WLCPD_E_LISTEN;
    }
    rxbuf = malloc(4096);
    memset(&c, 0, sizeof c);
    memset(&sc, 0, sizeof sc);
    c.out = malloc(OUTBUF_MAX);
    sc.out = conf->session_port ? malloc(OUTBUF_MAX) : NULL;
    c.fd = sc.fd = -1;
    c.conf = sc.conf = conf;
    c.app = sc.app = &app;
    c.transport = WLCP_TR_BT;
    sc.transport = WLCP_TR_SESSION;
    sc.tag = SESSION_TAG;
    if (!rxbuf || !c.out || (conf->session_port && !sc.out)) {
        rc = WLCPD_E_LOG;
        goto done;
    }
    memset(&env, 0, sizeof env);
    env.ctx = &c;
    env.tx = conn_tx;
    env.gate_ready = gate_ready;
    env.uptime_ms = NULL; /* CLOCK_MONOTONIC */
    env.policy = policy_cb;
    env.note = note_cb;
    env.ap_session = conf->airplay_session_path[0] ? ap_session_cb : NULL; /* the Bluetooth session only uses it (HANDOVER) */
    wlcp_session_init(&sess, conf, signer, &env);
    c.sess = &sess;
    senv = env;
    senv.ctx = &sc;
    wlcp_session_init(&ssess, conf, signer, &senv); /* the same signer: both sessions use it from this one thread */
    wlcp_session_set_transport(&ssess, WLCP_TR_SESSION);
    wlcp_rg_init(&rg, conf);
    if (conf->session_port && conf->ident_route_guidance && wlcp_rg_enabled(&rg)) {
        wlcp_rg_startup_clean(&rg);
        wlcp_session_set_rg(&ssess, &rg);
    }
    sc.sess = &ssess;
    wlcp_log(WL_INFO, "listening on bridge port %u", conf->bridge_port);
    if (conf->session_port) {
        slfd = make_listener(conf, conf->session_port);
        if (slfd < 0) {
            wlcp_log(WL_ERROR, "cannot listen on the session link port %u (tried again every %u s; Bluetooth is not affected)",
                     conf->session_port, SESSION_RELISTEN_MS / 1000);
            relisten_at = mono_ms() + SESSION_RELISTEN_MS;
        } else
            wlcp_log(WL_INFO, "listening on session link port %u", conf->session_port);
    }

    while (!*stop) {
        fd_set rs, ws;
        struct timeval tv;
        int maxfd = lfd, ms = SELECT_MAX_MS, d, r;
        wlcp_wifi_rt_round_begin(); /* all uaputl runs of this round share one uaputl_timeout_ms, one background poll */
        heartbeat(conf, mono_ms());   /* select waits at most SELECT_MAX_MS, so this runs at least every 2 s while the loop lives */
        {   /* the settings app: at most once a second, small files only (wlcp_app.h) */
            wlcp_app_live live;
            live.bt_link = c.fd >= 0;
            live.bt = sess.phone_bt;
            /* a link being set up (accept .. 0x4301, or the session link before its Wi-Fi answer): no flash writes now. A phone
               the policy holds does not count (it may stay on Bluetooth for the whole drive) */
            uint32_t tnow = mono_ms();
            if (c.fd < 0)
                bt_up_at = 0;
            else if (!bt_up_at)
                bt_up_at = tnow | 1u;
            if (sc.fd < 0)
                s_up_at = 0;
            else if (!s_up_at)
                s_up_at = tnow | 1u;
            live.setup_busy = (c.fd >= 0 && sess.phase != WP_CLOSED && sess.start_sent == 0 && !sess.policy_held &&
                               (uint32_t)(tnow - bt_up_at) < SETUP_QUIET_MAX_MS) ||
                              (sc.fd >= 0 && ssess.phase != WP_CLOSED && ssess.phase < WP_AVAIL_WAIT &&
                               (uint32_t)(tnow - s_up_at) < SETUP_QUIET_MAX_MS);
            wlcp_app_tick(&app, mono_ms(), &live);
        }
        /* fallback release (seen on another receiver): the phone still holds its Bluetooth iAP2 link bt_release_after_auth_ms after the session link
           authenticated -> one release request per session connection for the bridge library (it acts only with BT_RELEASE_ON) */
        if (conf->bt_release_after_auth_ms && conf->bt_release_path[0] && sc.fd >= 0 && ssess.auth_ok && rel_conn != n_sconn) {
            uint32_t now = mono_ms();
            if (!rel_at)
                rel_at = now + conf->bt_release_after_auth_ms;
            if ((int32_t)(now - rel_at) >= 0) {
                rel_conn = n_sconn;
                rel_at = 0;
                if (c.fd < 0)
                    wlcp_log(WL_INFO, "bt release: the Bluetooth iAP2 link is already closed %u ms after the session link authenticated",
                             conf->bt_release_after_auth_ms);
                else if (bt_release_write(conf->bt_release_path, now) == 0)
                    wlcp_log(WL_INFO, "bt release: the Bluetooth iAP2 link is still open %u ms after the session link authenticated: "
                             "release request written (the bridge library acts only with BT_RELEASE_ON)", conf->bt_release_after_auth_ms);
                else
                    wlcp_log(WL_WARN, "bt release: request file not written (errno %d)", errno);
            } else if ((int)(rel_at - now) < ms)
                ms = (int)(rel_at - now) + 1;
        } else if (sc.fd < 0 || !ssess.auth_ok)
            rel_at = 0;
        d = wlcp_gone_poll(&sess, mono_ms()); /* the phone-gone watch runs with or without a Bluetooth link */
        if (d == -2) /* it ran uaputl: ask again with a fresh clock (the next run is counted from the end of this one) */
            d = wlcp_gone_poll(&sess, mono_ms());
        if (d >= 0 && d < ms)
            ms = d;
        d = wlcp_chan_idle_poll(&sess, mono_ms()); /* the channel history before the first phone (V5-7) */
        if (d == -2)
            d = wlcp_chan_idle_poll(&sess, mono_ms());
        if (d >= 0 && d < ms)
            ms = d;
        if (ssess.rg) { /* the mailbox heartbeat, and latest.bin removed after the session link closed */
            wlcp_log_set_tag(SESSION_TAG);
            d = wlcp_rg_poll(&rg, mono_ms());
            wlcp_log_set_tag(NULL);
            if (d >= 0 && d < ms)
                ms = d;
        }
        if (conf->session_port && slfd < 0 && (int32_t)(mono_ms() - relisten_at) >= 0) {
            slfd = make_listener(conf, conf->session_port);
            if (slfd >= 0)
                wlcp_log(WL_INFO, "listening on session link port %u", conf->session_port);
            else
                relisten_at = mono_ms() + SESSION_RELISTEN_MS;
        }
        FD_ZERO(&rs);
        FD_ZERO(&ws);
        FD_SET(lfd, &rs);
        if (slfd >= 0) {
            FD_SET(slfd, &rs);
            if (slfd > maxfd)
                maxfd = slfd;
        }
        d = c.fd;
        ms = conn_prepare(&c, &rs, &ws, &maxfd, ms);
        if (d >= 0 && c.fd < 0)
            continue; /* dropped: go round again (as before: nothing else this round) */
        d = sc.fd;
        ms = conn_prepare(&sc, &rs, &ws, &maxfd, ms);
        if (d >= 0 && sc.fd < 0)
            continue;
        tv.tv_sec = ms / 1000;
        tv.tv_usec = (ms % 1000) * 1000;
        r = select(maxfd + 1, &rs, &ws, NULL, &tv);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            wlcp_log(WL_ERROR, "select failed: errno %d", errno);
            rc = WLCPD_E_LISTEN;
            break;
        }
        if (FD_ISSET(lfd, &rs))
            conn_accept(&c, lfd, &n_conn);
        if (slfd >= 0 && FD_ISSET(slfd, &rs))
            conn_accept(&sc, slfd, &n_sconn);
        conn_io(&c, &rs, rxbuf);
        conn_io(&sc, &rs, rxbuf);
    }
    wlcp_wifi_rt_round_end();
    wlcp_log(WL_INFO, "wlcpd stopping (%s)", *stop ? "signal" : "error");
    if (c.fd >= 0)
        conn_drop(&c, "daemon stopping");
    if (sc.fd >= 0)
        conn_drop(&sc, "daemon stopping");
    if (ssess.rg)
        wlcp_rg_shutdown(&rg, mono_ms()); /* latest.bin goes at once */
done:
    wlcp_app_stop(&app);
    if (conf->heartbeat_path[0])
        unlink(conf->heartbeat_path);
    memset(&g_hb, 0, sizeof g_hb);
    wlcp_btphone_remove(conf->bt_phone_path);
    close(lfd);
    if (slfd >= 0)
        close(slfd);
    free(rxbuf);
    free(c.out);
    free(sc.out);
    wlcpd_pid_release(conf->pid_path);
    wlcp_log_close();
    return rc;
}
