/* SPDX-License-Identifier: GPL-3.0-or-later */
/* wlcp-cluster: test daemon of the wireless CarPlay cluster producer. Listens on one TCP port for the phone's alt-screen stream
   (SETUP stream type 111; on the unit the receiver tells the phone this port in its SETUP reply), one connection at a time: a new
   connection replaces the old one (after a Wi-Fi drop without FIN the old TCP would otherwise block the phone's reconnect until
   the idle timeout; the ring owner and its session are kept when still ours, the new connection starts a fresh receive state,
   nonce counter 0, with the configured key), opens the screen records with the per-stream key (cluster_rx) and writes the video into the
   AID ring of the MOST bridge as producer `wireless` (cluster_producer). One thread, a poll() loop (10 ms while owning the ring,
   so a preemption by the cable is noticed well inside 100 ms), a key = value config file (cluster.conf.example), a capped log,
   a pid file, SIGTERM/SIGINT for a clean stop. The key comes from the config (64 hex digits, test use) and is never logged.
   accept() failing with EMFILE/ENFILE pauses accepting for 1 s (one log line per burst) instead of spinning on poll().
   Keyframe requests are only logged here: the receiver will send them to the phone (forceKeyFrame) on the AirPlay event channel.
   Usage: wlcp-cluster -c <config file> */
#include "clog.h"
#include "cluster_producer.h"
#include "cluster_rx.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#define CONF_MAX 8192

struct conf {
    char listen_ip[48];
    unsigned port;
    uint8_t key[32];
    int have_key;
    char log_path[200], pid_path[200], src_dir[200], ring_path[200], idr_path[200];
    unsigned log_cap_kb, log_floor_kb, stats_s, idle_ms, retake_ms, kf_min_ms, owner_idle_ms, test_accept_emfile;
    int log_level, create_ring;
};

static volatile sig_atomic_t stop_sig;
static void on_sig(int s) { stop_sig = s; }

static int parse_uint(const char *v, unsigned long max, unsigned *out)
{
    char *e;
    unsigned long x;
    if (!*v) return -1;
    errno = 0;
    x = strtoul(v, &e, 10);
    if (*e || errno || x > max) return -1;
    *out = (unsigned)x;
    return 0;
}

static int parse_bool(const char *v, int *out)
{
    if (!strcmp(v, "yes") || !strcmp(v, "1") || !strcmp(v, "on") || !strcmp(v, "true")) { *out = 1; return 0; }
    if (!strcmp(v, "no") || !strcmp(v, "0") || !strcmp(v, "off") || !strcmp(v, "false")) { *out = 0; return 0; }
    return -1;
}

static int copy_str(char *dst, size_t cap, const char *v)
{
    if (strlen(v) >= cap) return -1;
    strcpy(dst, v);
    return 0;
}

static int hexval(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

/* exactly 64 hex digits */
static int parse_key(const char *v, uint8_t key[32])
{
    if (strlen(v) != 64) return -1;
    for (int i = 0; i < 32; i++) {
        int a = hexval(v[2 * i]), b = hexval(v[2 * i + 1]);
        if (a < 0 || b < 0) { memset(key, 0, 32); return -1; }
        key[i] = (uint8_t)(a << 4 | b);
    }
    return 0;
}

/* "a.b.c.d:port" */
static int parse_addr(const char *v, char *ip, size_t ipcap, unsigned *port)
{
    const char *c = strrchr(v, ':');
    struct in_addr a;
    char tmp[48];
    if (!c || (size_t)(c - v) >= sizeof tmp || (size_t)(c - v) >= ipcap) return -1;
    memcpy(tmp, v, (size_t)(c - v));
    tmp[c - v] = 0;
    if (inet_pton(AF_INET, tmp, &a) != 1 || parse_uint(c + 1, 65535, port) != 0 || *port == 0) return -1;
    strcpy(ip, tmp);
    return 0;
}

static void conf_defaults(struct conf *c)
{
    memset(c, 0, sizeof *c);
    strcpy(c->log_path, "/ramdisk/wlcp/cluster.log");
    strcpy(c->pid_path, "/ramdisk/wlcp/cluster.pid");
    strcpy(c->src_dir, PMCP_MOST_SRC_DIR_DEFAULT);
    strcpy(c->ring_path, PMCP_MOST_RING_PATH_DEFAULT);
    strcpy(c->idr_path, PMCP_MOST_IDR_PATH_DEFAULT);
    c->log_cap_kb = 64;
    c->log_floor_kb = 1024;
    c->log_level = CL_INFO;
    c->stats_s = 10;
    c->idle_ms = 10000;
    c->retake_ms = 1000;
    c->kf_min_ms = 1000;
    c->owner_idle_ms = CLUSTER_OWNER_IDLE_MS;
}

static int conf_set(struct conf *c, const char *k, const char *v)
{
    unsigned x;
    if (!strcmp(k, "listen")) return parse_addr(v, c->listen_ip, sizeof c->listen_ip, &c->port);
    if (!strcmp(k, "stream_key")) { if (parse_key(v, c->key) != 0) return -1; c->have_key = 1; return 0; }
    if (!strcmp(k, "log_path")) return copy_str(c->log_path, sizeof c->log_path, v);
    if (!strcmp(k, "log_cap_kb")) return parse_uint(v, CLOG_CAP_MAX / 1024, &c->log_cap_kb);
    if (!strcmp(k, "log_floor_kb")) return parse_uint(v, 1u << 20, &c->log_floor_kb);
    if (!strcmp(k, "log_level")) { if (parse_uint(v, 3, &x) != 0) return -1; c->log_level = (int)x; return 0; }
    if (!strcmp(k, "pid_path")) return copy_str(c->pid_path, sizeof c->pid_path, v);
    if (!strcmp(k, "most_src_dir")) return copy_str(c->src_dir, sizeof c->src_dir, v);
    if (!strcmp(k, "ring_path")) return copy_str(c->ring_path, sizeof c->ring_path, v);
    if (!strcmp(k, "idr_path")) return copy_str(c->idr_path, sizeof c->idr_path, v);
    if (!strcmp(k, "create_ring")) return parse_bool(v, &c->create_ring);
    if (!strcmp(k, "stats_interval_s")) return parse_uint(v, 3600, &c->stats_s);
    if (!strcmp(k, "idle_timeout_ms")) return parse_uint(v, 600000, &c->idle_ms);
    if (!strcmp(k, "retake_ms")) return parse_uint(v, 60000, &c->retake_ms) != 0 || c->retake_ms < CLUSTER_RETAKE_MIN_MS ? -1 : 0;
    if (!strcmp(k, "owner_idle_ms")) return parse_uint(v, 600000, &c->owner_idle_ms) != 0 || c->owner_idle_ms < 200 ? -1 : 0;
    if (!strcmp(k, "test_accept_emfile")) return parse_uint(v, 100, &c->test_accept_emfile);   /* tests only */
    if (!strcmp(k, "keyframe_min_ms")) return parse_uint(v, 60000, &c->kf_min_ms);
    return -1;
}

static char *trim(char *s)
{
    char *e;
    while (*s == ' ' || *s == '\t') s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
    if (e - s >= 2 && s[0] == '"' && e[-1] == '"') { e[-1] = 0; s++; }
    return s;
}

static int conf_load(struct conf *c, const char *path, char *err, size_t errcap)
{
    char buf[CONF_MAX + 1], *line, *save = NULL;
    size_t n;
    int ln = 0, rc = 0;
    FILE *f = fopen(path, "r");
    if (!f) { snprintf(err, errcap, "cannot open the config file"); return -1; }
    n = fread(buf, 1, CONF_MAX + 1, f);
    fclose(f);
    if (n > CONF_MAX) { snprintf(err, errcap, "config file larger than %d bytes", CONF_MAX); memset(buf, 0, sizeof buf); return -1; }
    buf[n] = 0;
    for (line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *eq, *k, *v;
        ln++;
        k = trim(line);
        if (!*k || *k == '#') continue;
        eq = strchr(k, '=');
        if (!eq) { snprintf(err, errcap, "line %d: no '='", ln); rc = -1; break; }
        *eq = 0;
        v = trim(eq + 1);
        k = trim(k);
        /* the message names the key only, never the value (it may be the stream key) */
        if (conf_set(c, k, v) != 0) { snprintf(err, errcap, "line %d: bad key or value for '%.40s'", ln, k); rc = -1; break; }
    }
    memset(buf, 0, sizeof buf);
    if (rc == 0 && !c->port) { snprintf(err, errcap, "listen is required"); rc = -1; }
    if (rc == 0 && !c->have_key) { snprintf(err, errcap, "stream_key is required (64 hex digits)"); rc = -1; }
    return rc;
}

static int pid_claim(const char *path)
{
    char b[32];
    FILE *f;
    if (!*path) return 0;
    f = fopen(path, "r");
    if (f) {
        long p = 0;
        if (fgets(b, sizeof b, f)) p = strtol(b, NULL, 10);
        fclose(f);
        if (p > 0 && p != (long)getpid() && kill((pid_t)p, 0) == 0) return -1;
    }
    f = fopen(path, "w");
    if (!f) return -1;
    fprintf(f, "%ld\n", (long)getpid());
    fclose(f);
    return 0;
}

static void pid_release(const char *path)
{
    char b[32];
    FILE *f;
    if (!*path || !(f = fopen(path, "r"))) return;
    if (fgets(b, sizeof b, f) && strtol(b, NULL, 10) == (long)getpid()) unlink(path);
    fclose(f);
}

static int tcp_listen(const char *ip, unsigned port)
{
    struct sockaddr_in a;
    int one = 1, fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, ip, &a.sin_addr);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) != 0 || listen(fd, 1) != 0) { close(fd); return -1; }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    return fd;
}

/* ---- per-connection glue ---- */
struct ctx {
    cluster_producer cp;
    int fatal;
    unsigned long kf_cb;
};

static void log_cb(void *c, int level, const char *msg) { (void)c; cl_log(level, "%s", msg); }
static void kf_cb(void *c, const char *why) { ((struct ctx *)c)->kf_cb++; (void)why; /* logged by the producer */ }

static void rx_event(void *c, const cluster_rx_event *ev)
{
    struct ctx *x = c;
    switch (ev->type) {
    case CRX_EV_CONFIG: cluster_producer_config(&x->cp, ev->data, ev->len); break;
    case CRX_EV_FRAME: cluster_producer_frame(&x->cp, ev->data, ev->len, ev->ntp, ev->keyframe); break;
    case CRX_EV_KEEPALIVE: break;
    case CRX_EV_ERROR:
        if (ev->fatal) { x->fatal = ev->err; cl_log(CL_ERROR, "stream: %s (opcode %u), ending the connection", cluster_rx_strerror(ev->err), ev->opcode); }
        else { cl_log(CL_WARN, "stream: %s (opcode %u), record dropped", cluster_rx_strerror(ev->err), ev->opcode); cluster_producer_stream_error(&x->cp, "stream-error"); }
        break;
    }
}

static void log_stats(const char *what, const cluster_rx *rx, const cluster_producer *cp)
{
    const cluster_rx_stats *r = &rx->st;
    const cluster_producer_stats *s = &cp->st;
    cl_log(CL_INFO, "%s: rx bytes=%llu records=%llu frames=%llu keyframes=%llu configs=%llu keepalives=%llu oversize=%llu malformed=%llu "
         "unknown=%llu cfg_refused=%llu drop_cfg=%llu | ring frames=%llu keyframes=%llu configs=%llu drop_no_config=%llu drop_not_owner=%llu drop_wait_key=%llu "
         "kf_requests=%llu idr_files=%llu gen_changes=%llu preemptions=%llu idle_releases=%llu idle_retakes=%llu state=%s", what,
         r->bytes, r->records, r->frames, r->keyframes, r->configs, r->keepalives, r->oversize, r->malformed, r->unknown,
         r->cfg_refused, r->drop_cfg, s->frames_out, s->keyframes_out, s->configs_out, s->drop_no_config, s->drop_not_owner,
         s->drop_wait_key, s->kf_requests, s->idr_files, s->gen_changes, s->preemptions, s->idle_releases, s->idle_retakes,
         cluster_producer_state_name(cp->state));
}

static const char *start_result(int r)
{
    return r == CP_OK ? "streaming to the ring" : r == CP_E_BUSY ? "ring owned by another live source, waiting"
         : r == CP_E_NORING ? "ring missing or not initialised by the bridge, waiting" : "I/O error, waiting";
}

int main(int argc, char **argv)
{
    static struct conf c;
    static cluster_rx rx;
    static struct ctx x;
    static uint8_t buf[65536];
    char err[160];
    const char *cpath = NULL;
    int lfd = -1, cfd = -1, rc = 1, last_start = CP_OK, accept_burst = 0;
    unsigned emfile_left, retake_ms;
    uint64_t last_rx = 0, last_try = 0, last_stats, accept_resume = 0;
    cluster_producer_cfg pc;
    struct sigaction sa;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-c") && i + 1 < argc) cpath = argv[++i];
        else { fprintf(stderr, "usage: wlcp-cluster -c <config file>\n"); return 2; }
    }
    if (!cpath) { fprintf(stderr, "usage: wlcp-cluster -c <config file>\n"); return 2; }
    conf_defaults(&c);
    if (conf_load(&c, cpath, err, sizeof err) != 0) { fprintf(stderr, "wlcp-cluster: %s\n", err); memset(c.key, 0, sizeof c.key); return 2; }
    if (cl_log_open(c.log_path, c.log_cap_kb * 1024u, c.log_level, c.log_floor_kb) != 0) {
        fprintf(stderr, "wlcp-cluster: cannot open the log (or below the free-space floor)\n");
        return 2;
    }
    if (pid_claim(c.pid_path) != 0) { cl_log(CL_ERROR, "another instance runs or the pid file cannot be written"); cl_log_close(); return 3; }

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sig;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, NULL);

    memset(&pc, 0, sizeof pc);
    pc.src_dir = c.src_dir;
    pc.ring_path = c.ring_path;
    pc.idr_path = c.idr_path;
    pc.create_ring = c.create_ring;
    pc.keyframe_min_ms = c.kf_min_ms;
    pc.owner_idle_ms = c.owner_idle_ms;
    pc.want_keyframe = kf_cb;
    pc.log = log_cb;
    pc.ctx = &x;
    cluster_producer_init(&x.cp, &pc);

    lfd = tcp_listen(c.listen_ip, c.port);
    if (lfd < 0) { cl_log(CL_ERROR, "cannot listen on port %u", c.port); goto out; }
    cl_log(CL_INFO, "wlcp-cluster running: port %u, ring %s, src dir %s%s", c.port, c.ring_path, c.src_dir,
         c.create_ring ? " (create_ring: TEST ONLY)" : "");
    last_stats = pmcp_now_ms();
    emfile_left = c.test_accept_emfile;
    retake_ms = c.retake_ms < CLUSTER_RETAKE_MIN_MS ? CLUSTER_RETAKE_MIN_MS : c.retake_ms;
    rc = 0;

    while (!stop_sig) {
        struct pollfd pf[2];
        int np = 0, tmo;
        uint64_t now;
        const char *end = NULL;
        int li = -1, ci = -1;
        now = pmcp_now_ms();
        /* the listener is not watched while accepting is paused (EMFILE/ENFILE): poll would report it ready at once again */
        if (now >= accept_resume) { li = np; pf[np].fd = lfd; pf[np].events = POLLIN; pf[np].revents = 0; np++; }
        if (cfd >= 0) { ci = np; pf[np].fd = cfd; pf[np].events = POLLIN; pf[np].revents = 0; np++; }
        tmo = x.cp.state == CPS_ACTIVE || x.cp.kf_pending ? 10 : 100;
        if (li < 0 && accept_resume - now < (uint64_t)tmo) tmo = (int)(accept_resume - now) + 1;
        if (poll(pf, (nfds_t)np, tmo) < 0 && errno != EINTR) { cl_log(CL_ERROR, "poll failed"); rc = 1; break; }
        now = pmcp_now_ms();

        if (li >= 0 && (pf[li].revents & POLLIN)) {
            int nfd;
            if (emfile_left > 0) { emfile_left--; nfd = -1; errno = EMFILE; }   /* test hook: as if out of descriptors */
            else nfd = accept(lfd, NULL, NULL);
            if (nfd < 0 && (errno == EMFILE || errno == ENFILE)) {
                if (!accept_burst)
                    cl_log(CL_WARN, "accept: out of file descriptors (%s), new connections paused for 1 s at a time",
                           errno == EMFILE ? "EMFILE" : "ENFILE");
                accept_burst = 1;
                accept_resume = now + 1000;
            } else if (nfd >= 0) {
                accept_burst = 0;
                if (cfd >= 0) {
                    /* the phone reconnected (the old TCP may hang after a Wi-Fi drop): the new connection wins; the owner
                       and its session stay when still ours, the receive state starts over (nonce counter 0) */
                    log_stats("connection replaced", &rx, &x.cp);
                    cl_log(CL_INFO, "new connection replaces the old one (old receive state ended)");
                    close(cfd);
                    cluster_rx_wipe(&rx);
                }
                cfd = nfd;
                fcntl(cfd, F_SETFL, fcntl(cfd, F_GETFL) | O_NONBLOCK);
                cluster_rx_init(&rx, c.key);
                x.fatal = 0;
                memset(&x.cp.st, 0, sizeof x.cp.st);
                cluster_producer_new_stream(&x.cp);
                if (x.cp.state == CPS_ACTIVE) {
                    last_start = CP_OK;
                    cl_log(CL_INFO, "connection accepted: ring owner kept, streaming to the ring");
                } else {
                    last_start = cluster_producer_start(&x.cp);
                    cl_log(CL_INFO, "connection accepted: %s", start_result(last_start));
                }
                last_try = last_rx = now;
            }
        }
        if (cfd >= 0 && ci >= 0 && (pf[ci].revents & (POLLIN | POLLHUP | POLLERR))) {
            for (int burst = 0; burst < 64 && !end; burst++) {
                ssize_t n = recv(cfd, buf, sizeof buf, 0);
                if (n > 0) {
                    last_rx = now;
                    if (cluster_rx_feed(&rx, buf, (size_t)n, rx_event, &x) != 0) end = "error";
                } else if (n == 0) {
                    end = "done";
                } else {
                    if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) end = "phone-gone";
                    break;
                }
            }
        }
        if (cfd >= 0) {
            int was = x.cp.state;
            cluster_producer_tick(&x.cp);
            if (was == CPS_ACTIVE && x.cp.state == CPS_PREEMPTED) last_try = now;
            if (!end && (x.cp.state == CPS_BUSY || x.cp.state == CPS_PREEMPTED) && now - last_try >= retake_ms) {
                int r = cluster_producer_start(&x.cp);
                last_try = now;
                if (r != last_start || r == CP_OK) cl_log(CL_INFO, "retake: %s", start_result(r));
                last_start = r;
            }
            if (!end && c.idle_ms && now - last_rx >= c.idle_ms) { end = "phone-gone"; cl_log(CL_WARN, "no data for %u ms", c.idle_ms); }
            if (end) {
                cluster_producer_stop(&x.cp, end);
                log_stats("connection end", &rx, &x.cp);
                cl_log(CL_INFO, "connection closed (%s)", end);
                close(cfd);
                cfd = -1;
                cluster_rx_wipe(&rx);
            }
        }
        if (c.stats_s && now - last_stats >= (uint64_t)c.stats_s * 1000u) {
            last_stats = now;
            if (cfd >= 0) log_stats("stats", &rx, &x.cp);
        }
    }
out:
    if (cfd >= 0) {
        cluster_producer_stop(&x.cp, stop_sig == SIGINT ? "sigint" : stop_sig ? "sigterm" : "error");
        log_stats("connection end", &rx, &x.cp);
        close(cfd);
        cluster_rx_wipe(&rx);
    }
    if (lfd >= 0) close(lfd);
    memset(c.key, 0, sizeof c.key);
    pid_release(c.pid_path);
    cl_log(CL_INFO, rc == 0 ? "stopped (clean)" : "stopped (error)");
    cl_log_close();
    return rc;
}
