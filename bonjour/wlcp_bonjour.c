/* SPDX-License-Identifier: GPL-3.0-or-later
 * wlcp-bonjour: advertise the AirPlay receiver (_airplay._tcp, port 5000) on the hotspot interface and send the CarPlay
 * Control "connect" command to every phone that registers _carplay-ctrl._tcp there. See README.md.
 *
 *   wlcp-bonjour [-c config] [-n]     -n: check the configuration and exit (0 = usable). Foreground; SIGTERM stops it.
 *
 * Discovery order (our phone capture, private notes section 2.1 and
 * phone-carlinkit-20261120.md): the phone browses _airplay._tcp, registers its own _carplay-ctrl._tcp on an ephemeral port,
 * and connects to the receiver only after the accessory has sent it the connect command for the receiver's deviceID.
 *
 * Single-threaded: one select() loop over the DNS-SD connections (each DNSServiceRef is one socket to mdnsd), a signal
 * self-pipe and a 250 ms tick for timers. A failure of the register, own-record or browse connection (mdnsd restarted or
 * killed: the factory dio_manager kills mdnsd on media teardown per luka-dev/mib2q-carplay-rgi, as summarised in our
 * external-wireless-repos-20261117.md) tears everything down and sets it up again with backoff 1, 2, 4 .. 30 s. */
#include "dnssd_api.h"
#include "wb.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAX_INST 16
#define STALE_KEEP_MS 5000u
#define UP_RESET_MS 30000u
#define TICK_MS 250

enum { ST_FREE, ST_NEW, ST_RESOLVING, ST_RESOLVED, ST_ADDR, ST_READY, ST_ATTEMPT, ST_DONE };

typedef struct {
    int state;
    char name[64], regtype[64], domain[64]; /* never logged in full */
    uint32_t ifindex;
    int present;
    DNSServiceRef op; /* resolve or address lookup in flight */
    char host[256];
    uint16_t port_be;
    uint32_t addr_be;
    unsigned attempts;
    uint64_t deadline, next_try;
    int stale;
    uint64_t stale_until;
} inst;

static struct {
    wb_conf c;
    wb_dnssd d;
    uint32_t ifindex;
    DNSServiceRef reg, rec_conn, browse;
    DNSRecordRef rec;
    int up, drop, reg_ok, rec_ok;
    uint64_t up_since, next_setup, next_pk_poll, next_rx_poll;
    int rx_state, rx_want;
    unsigned backoff_s;
    char devid_txt[24], devid_hdr[24];
    char pi[37], pk[65];
    struct stat pk_st;
    int pk_have;
    uint8_t txt[WB_TXT_MAX_BYTES];
    int txtlen;
    char hostfull[80];
    inst in[MAX_INST];
    int sigpipe[2];
    int attempted; /* a connect attempt ran in this loop round (one per round: each blocks up to connect + io timeout) */
    uint64_t hb_at, hb_n;
    int hb_warned;
} G;

static volatile sig_atomic_t g_stop, g_usr1;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void on_signal(int s)
{
    int e = errno;
    if (s == SIGUSR1)
        g_usr1 = 1;
    else
        g_stop = 1;
    if (write(G.sigpipe[1], "x", 1) < 0) {
    }
    errno = e;
}

static const char *iface_label(void) { return G.c.interface; }

static void dealloc(DNSServiceRef *r)
{
    if (*r)
        G.d.dealloc(*r);
    *r = NULL;
}

static void inst_free(inst *p)
{
    dealloc(&p->op);
    memset(p, 0, sizeof *p);
}

static void masked(const inst *p, char *out, size_t cap) { wb_mask_name(p->name, out, cap); }

/* ---------------- callbacks (they only record results; the loop acts on them) ---------------- */

static void reg_cb(DNSServiceRef r, DNSServiceFlags f, DNSServiceErrorType e, const char *name, const char *type,
                   const char *dom, void *ctx)
{
    char m[16];
    (void)r, (void)f, (void)type, (void)dom, (void)ctx;
    if (e) {
        wb_log("register: error %d", (int)e);
        G.drop = 1;
        return;
    }
    if (!G.reg_ok) {
        G.reg_ok = 1;
        if (strcmp(name, G.c.name)) {
            wb_mask_name(name, m, sizeof m);
            wb_log("register: mdnsd renamed the service (name conflict) to '%s'", m);
        }
    }
}

static void rec_cb(DNSServiceRef r, DNSRecordRef rr, DNSServiceFlags f, DNSServiceErrorType e, void *ctx)
{
    (void)r, (void)rr, (void)f, (void)ctx;
    if (e) {
        wb_log("own A record: error %d", (int)e);
        G.drop = 1;
        return;
    }
    G.rec_ok = 1;
}

static inst *inst_find(const char *name, const char *type, const char *dom)
{
    int i;
    for (i = 0; i < MAX_INST; i++)
        if (G.in[i].state != ST_FREE && !strcmp(G.in[i].name, name) && !strcmp(G.in[i].regtype, type) &&
            !strcmp(G.in[i].domain, dom))
            return &G.in[i];
    return NULL;
}

static void browse_cb(DNSServiceRef r, DNSServiceFlags f, uint32_t ifi, DNSServiceErrorType e, const char *name,
                      const char *type, const char *dom, void *ctx)
{
    inst *p;
    char m[16];
    int i;
    (void)r, (void)ctx;
    if (e) {
        wb_log("browse: error %d", (int)e);
        G.drop = 1;
        return;
    }
    if (strlen(name) >= sizeof p->name || strlen(type) >= sizeof p->regtype || strlen(dom) >= sizeof p->domain)
        return;
    wb_mask_name(name, m, sizeof m);
    p = inst_find(name, type, dom);
    if (!(f & WB_DNSSD_FLAG_ADD)) {
        if (p && --p->present <= 0) {
            wb_log("phone '%s' removed its control service", m);
            inst_free(p);
        }
        return;
    }
    if (p) {
        p->present++;
        if (p->stale) { /* seen again after an mdnsd reconnect: the connect was already sent, do not repeat it */
            p->stale = 0;
            p->stale_until = 0;
            wb_logv("phone '%s' still present after reconnect", m);
        }
        return;
    }
    for (i = 0; i < MAX_INST && G.in[i].state != ST_FREE; i++)
        ;
    if (i == MAX_INST) {
        wb_log("phone '%s' ignored: instance table full", m);
        return;
    }
    p = &G.in[i];
    memset(p, 0, sizeof *p);
    strcpy(p->name, name);
    strcpy(p->regtype, type);
    strcpy(p->domain, dom);
    p->ifindex = ifi;
    p->present = 1;
    p->state = ST_NEW;
    wb_log("phone '%s' found (%s)", m, G.c.ctrl_type);
}

static void resolve_cb(DNSServiceRef r, DNSServiceFlags f, uint32_t ifi, DNSServiceErrorType e, const char *full,
                       const char *host, uint16_t port, uint16_t tl, const unsigned char *txt, void *ctx)
{
    inst *p = ctx;
    char m[16];
    (void)r, (void)f, (void)full, (void)tl, (void)txt;
    if (p->state != ST_RESOLVING)
        return;
    masked(p, m, sizeof m);
    if (e || strlen(host) >= sizeof p->host) {
        wb_log("phone '%s': resolve failed (%d)", m, (int)e);
        p->state = ST_DONE;
        return;
    }
    strcpy(p->host, host);
    p->port_be = port;
    p->ifindex = ifi;
    p->state = ST_RESOLVED;
}

static void addr_cb(DNSServiceRef r, DNSServiceFlags f, uint32_t ifi, DNSServiceErrorType e, const char *hn,
                    const struct sockaddr *sa, uint32_t ttl, void *ctx)
{
    inst *p = ctx;
    char m[16];
    (void)r, (void)ifi, (void)hn, (void)ttl;
    if (p->state != ST_ADDR)
        return;
    masked(p, m, sizeof m);
    if (e) {
        wb_log("phone '%s': address lookup failed (%d)", m, (int)e);
        p->state = ST_DONE;
        return;
    }
    if (!(f & WB_DNSSD_FLAG_ADD) || !sa || sa->sa_family != AF_INET)
        return;
    p->addr_be = ((const struct sockaddr_in *)(const void *)sa)->sin_addr.s_addr;
    if (!p->addr_be)
        return;
    p->state = ST_READY;
}

static void query_cb(DNSServiceRef r, DNSServiceFlags f, uint32_t ifi, DNSServiceErrorType e, const char *full,
                     uint16_t rrtype, uint16_t rrclass, uint16_t rdlen, const void *rdata, uint32_t ttl, void *ctx)
{
    inst *p = ctx;
    char m[16];
    (void)r, (void)ifi, (void)full, (void)rrclass, (void)ttl;
    if (p->state != ST_ADDR)
        return;
    masked(p, m, sizeof m);
    if (e) {
        wb_log("phone '%s': address query failed (%d)", m, (int)e);
        p->state = ST_DONE;
        return;
    }
    if (!(f & WB_DNSSD_FLAG_ADD) || rrtype != WB_DNSSD_TYPE_A || rdlen != 4)
        return;
    memcpy(&p->addr_be, rdata, 4);
    if (p->addr_be)
        p->state = ST_READY;
}

/* ---------------- setup / teardown ---------------- */

static int need_pi(void)
{
    int i;
    for (i = 0; i < G.c.ntxt; i++)
        if (!G.c.txt[i].removed && G.c.txt[i].kind == WB_TXT_AUTO_PI)
            return 1;
    return 0;
}

static int need_pk(void)
{
    int i;
    for (i = 0; i < G.c.ntxt; i++)
        if (!G.c.txt[i].removed && G.c.txt[i].kind == WB_TXT_AUTO_PK)
            return G.c.pk_file[0] != 0;
    return 0;
}

static void pk_refresh(int *changed)
{
    struct stat st;
    char err[160];
    int have = need_pk() && !stat(G.c.pk_file, &st);
    *changed = 0;
    if (have == G.pk_have && (!have || (st.st_mtime == G.pk_st.st_mtime && st.st_size == G.pk_st.st_size)))
        return;
    *changed = 1;
    G.pk_have = have;
    G.pk[0] = 0;
    if (!have)
        return;
    G.pk_st = st;
    if (wb_pk_load(G.c.pk_file, G.pk, err, sizeof err) != 1) {
        wb_log("pk left out: %s", err);
        G.pk[0] = 0;
    }
}

static int build_txt(void)
{
    char err[160];
    G.txtlen = wb_build_txt(&G.c, G.devid_txt, G.pi, G.pk, G.txt, sizeof G.txt, err, sizeof err);
    if (G.txtlen < 0) {
        wb_log("TXT: %s", err);
        return -1;
    }
    return 0;
}

/* resolve the identity values; 0 ok */
static int identity(void)
{
    uint8_t mac[6];
    char err[160];
    int ch;
    if (G.c.device_id_auto) {
        if (wb_iface_mac(G.c.interface, mac)) {
            wb_log("no MAC address on %s yet", iface_label());
            return -1;
        }
    } else
        memcpy(mac, G.c.device_mac, 6);
    wb_format_id(mac, G.c.txt_id_format, G.devid_txt, sizeof G.devid_txt);
    wb_format_id(mac, G.c.id_format, G.devid_hdr, sizeof G.devid_hdr);
    if (need_pi() && wb_pi_load(G.c.pi_file, 1, G.pi, err, sizeof err)) {
        wb_log("pi: %s", err);
        return -1;
    }
    pk_refresh(&ch);
    return build_txt();
}

static void teardown(const char *why)
{
    int i;
    uint64_t t = now_ms();
    for (i = 0; i < MAX_INST; i++) {
        inst *p = &G.in[i];
        if (p->state == ST_FREE)
            continue;
        if (p->state == ST_DONE) { /* keep it until the new browse confirms or the keep time ends */
            p->stale = 1;
            p->stale_until = 0;
            p->present = 0;
        } else
            inst_free(p); /* in progress: start over when the phone is seen again */
    }
    dealloc(&G.browse);
    dealloc(&G.reg);
    dealloc(&G.rec_conn); /* frees the record too */
    G.rec = NULL;
    if (G.up && t - G.up_since >= UP_RESET_MS)
        G.backoff_s = 0;
    G.backoff_s = G.backoff_s ? G.backoff_s * 2 : 1;
    if (G.backoff_s > G.c.backoff_max_s)
        G.backoff_s = G.c.backoff_max_s;
    G.up = G.reg_ok = G.rec_ok = G.drop = 0;
    G.next_setup = t + (uint64_t)G.backoff_s * 1000u;
    wb_log("%s; next registration in %u s", why, G.backoff_s);
}

/* receiver state file (cable wins): the registration lives only while airplayd says "listening" */
static void withdraw(void)
{
    int i;
    for (i = 0; i < MAX_INST; i++)
        if (G.in[i].state != ST_FREE)
            inst_free(&G.in[i]);
    dealloc(&G.browse);
    dealloc(&G.reg); /* withdraws the service (goodbye packet) */
    dealloc(&G.rec_conn);
    G.rec = NULL;
    G.up = G.reg_ok = G.rec_ok = G.drop = 0;
    G.backoff_s = 0;
    G.next_setup = now_ms();
}

static void rx_poll(uint64_t t)
{
    static const char *const names[] = {"missing", "invalid", "listening", "yielded", "idle", "dead pid"};
    int st;
    if (t < G.next_rx_poll)
        return;
    G.next_rx_poll = t + 1000u;
    if (!G.c.receiver_state_path[0]) {
        G.rx_want = 1;
        return;
    }
    st = wb_rstate_read(G.c.receiver_state_path);
    if (st != G.rx_state) {
        if (st == WB_RX_LISTENING)
            wb_log("receiver state: listening -> advertising");
        else
            wb_log("receiver state: %s -> registration withdrawn", names[st]);
        G.rx_state = st;
    }
    G.rx_want = st == WB_RX_LISTENING;
    if (!G.rx_want && G.up)
        withdraw();
}

static int setup(void)
{
    char err[200];
    DNSServiceErrorType e;
    const char *dom = G.c.domain[0] ? G.c.domain : NULL;
    const char *host = NULL;
    uint64_t t;
    int i;
    if (!G.d.handle && wb_dnssd_load(&G.d, G.c.dnssd_lib, err, sizeof err)) {
        teardown(err);
        return -1;
    }
    if (!strcmp(G.c.interface, "any"))
        G.ifindex = WB_DNSSD_IF_ANY;
    else if (!strcmp(G.c.interface, "localonly"))
        G.ifindex = WB_DNSSD_IF_LOCAL_ONLY;
    else if ((G.ifindex = if_nametoindex(G.c.interface)) == 0) {
        teardown("interface not present");
        return -1;
    }
    if (identity()) {
        teardown("identity not ready");
        return -1;
    }
    if (G.c.host_name[0]) {
        struct in_addr a;
        uint32_t addr_be;
        if (!G.d.create_conn || !G.d.register_record) {
            teardown("library has no record registration (host_name needs it)");
            return -1;
        }
        if (!strcmp(G.c.host_addr, "auto")) {
            if (wb_iface_ipv4(G.c.interface, &addr_be)) {
                teardown("no IPv4 address on the interface yet");
                return -1;
            }
        } else {
            if (inet_pton(AF_INET, G.c.host_addr, &a) != 1) {
                teardown("host_addr is not an IPv4 address");
                return -1;
            }
            addr_be = a.s_addr;
        }
        snprintf(G.hostfull, sizeof G.hostfull, "%s.%s", G.c.host_name, dom ? dom : "local.");
        if ((e = G.d.create_conn(&G.rec_conn)) != 0 ||
            (e = G.d.register_record(G.rec_conn, &G.rec, WB_DNSSD_FLAG_UNIQUE, G.ifindex, G.hostfull, WB_DNSSD_TYPE_A,
                                     WB_DNSSD_CLASS_IN, 4, &addr_be, 120, rec_cb, NULL)) != 0) {
            snprintf(err, sizeof err, "own A record failed (%d)", (int)e);
            teardown(err);
            return -1;
        }
        host = G.hostfull;
    }
    e = G.d.reg(&G.reg, 0, G.ifindex, G.c.name, G.c.service_type, dom, host, (uint16_t)htons((uint16_t)G.c.port), /* QNX: the macro is int */
                (uint16_t)G.txtlen, G.txt, reg_cb, NULL);
    if (e) {
        snprintf(err, sizeof err, "register failed (%d)", (int)e);
        teardown(err);
        return -1;
    }
    if (G.c.connect) {
        e = G.d.browse(&G.browse, 0, G.ifindex, G.c.ctrl_type, dom, browse_cb, NULL);
        if (e) {
            snprintf(err, sizeof err, "browse failed (%d)", (int)e);
            teardown(err);
            return -1;
        }
    }
    t = now_ms();
    for (i = 0; i < MAX_INST; i++)
        if (G.in[i].state != ST_FREE && G.in[i].stale)
            G.in[i].stale_until = t + STALE_KEEP_MS;
    G.up = 1;
    G.up_since = t;
    G.next_pk_poll = t + (uint64_t)G.c.pk_poll_s * 1000u;
    wb_log("registering %s on %s (index %u) port %u, TXT %d bytes%s%s; connect %s", G.c.service_type, iface_label(),
           (unsigned)G.ifindex, G.c.port, G.txtlen, host ? ", own A record " : "", host ? G.c.host_name : "",
           G.c.connect ? "on" : "off");
    return 0;
}

/* ---------------- per-phone progress ---------------- */

static void attempt(inst *p)
{
    char req[1024], host[16], status[160], why[120], m[16], ip[24];
    struct in_addr a;
    int n, code;
    unsigned port = ntohs(p->port_be);
    a.s_addr = p->addr_be;
    inet_ntop(AF_INET, &a, host, sizeof host);
    masked(p, m, sizeof m);
    wb_mask_ipv4(p->addr_be, ip, sizeof ip);
    n = wb_build_request(&G.c, G.devid_hdr, host, port, req, sizeof req);
    if (n < 0) {
        wb_log("phone '%s': connect request does not fit", m);
        p->state = ST_DONE;
        return;
    }
    if (!G.c.test_hooks) { /* the phone's address and port come from the network: connect only on our own link */
        uint32_t ia = 0, im = 0;
        const char *why_not;
        wb_iface_ipv4_mask(G.c.interface, &ia, &im);
        why_not = wb_ctrl_target_refusal(p->addr_be, ia, im, port);
        if (why_not) {
            wb_log("phone '%s' at %s:%u: not contacted (%s)", m, ip, port, why_not);
            p->state = ST_DONE;
            return;
        }
    }
    p->attempts++;
    code = wb_ctrl_attempt(p->addr_be, p->port_be, req, (size_t)n, G.c.connect_timeout_ms, G.c.io_timeout_ms, status,
                           sizeof status, why, sizeof why);
    if (code >= 200 && code < 300) {
        wb_log("phone '%s' at %s:%u: connect sent (%d bytes), attempt %u/%u, reply %d", m, ip, port, n, p->attempts,
               G.c.retries + 1, code);
        p->state = ST_DONE;
        return;
    }
    if (code > 0)
        wb_log("phone '%s' at %s:%u: attempt %u/%u, reply %d", m, ip, port, p->attempts, G.c.retries + 1, code);
    else
        wb_log("phone '%s' at %s:%u: attempt %u/%u failed: %s", m, ip, port, p->attempts, G.c.retries + 1, why);
    if (p->attempts > G.c.retries) {
        wb_log("phone '%s': gave up after %u attempts", m, p->attempts);
        p->state = ST_DONE;
        return;
    }
    p->next_try = now_ms() + G.c.retry_gap_ms;
}

static void advance(inst *p, uint64_t t)
{
    DNSServiceErrorType e;
    char m[16];
    masked(p, m, sizeof m);
    switch (p->state) {
    case ST_NEW:
        e = G.d.resolve(&p->op, 0, p->ifindex, p->name, p->regtype, p->domain, resolve_cb, p);
        if (e) {
            wb_log("phone '%s': resolve start failed (%d)", m, (int)e);
            p->op = NULL;
            p->state = ST_DONE;
            return;
        }
        p->deadline = t + G.c.resolve_timeout_ms;
        p->state = ST_RESOLVING;
        break;
    case ST_RESOLVED:
        dealloc(&p->op);
        p->state = ST_ADDR;
        if (G.d.getaddrinfo)
            e = G.d.getaddrinfo(&p->op, 0, p->ifindex, WB_DNSSD_PROTO_IPV4, p->host, addr_cb, p);
        else
            e = G.d.query_record(&p->op, 0, p->ifindex, p->host, WB_DNSSD_TYPE_A, WB_DNSSD_CLASS_IN, query_cb, p);
        if (e) {
            wb_log("phone '%s': address lookup start failed (%d)", m, (int)e);
            p->op = NULL;
            p->state = ST_DONE;
        }
        break;
    case ST_RESOLVING:
    case ST_ADDR:
        if (t >= p->deadline) {
            wb_log("phone '%s': %s timed out", m, p->state == ST_ADDR ? "address lookup" : "resolve");
            dealloc(&p->op);
            p->state = ST_DONE;
        }
        break;
    case ST_READY:
        dealloc(&p->op);
        p->attempts = 0;
        p->next_try = t;
        p->state = ST_ATTEMPT;
        /* fall through */
    case ST_ATTEMPT:
        if (t >= p->next_try && !G.attempted) { /* another phone waits for the next round (250 ms) */
            G.attempted = 1;
            attempt(p);
        }
        break;
    case ST_DONE:
        dealloc(&p->op);
        if (p->stale && p->stale_until && t >= p->stale_until) {
            wb_logv("phone '%s' gone during the reconnect, forgotten", m);
            inst_free(p);
        }
        break;
    default:
        break;
    }
}

/* ---------------- main loop ---------------- */

static int process(DNSServiceRef r)
{
    DNSServiceErrorType e = G.d.process(r);
    return e ? -1 : 0;
}

static void test_drop(void)
{
    /* test hook: cut the register connection the way an mdnsd exit does (the socket reaches EOF) */
    if (G.reg) {
        wb_log("test hook: closing the DNS-SD register connection");
        shutdown(G.d.sockfd(G.reg), SHUT_RDWR);
    }
}

static void pk_poll(uint64_t t)
{
    int ch;
    if (!G.c.pk_poll_s || t < G.next_pk_poll)
        return;
    G.next_pk_poll = t + (uint64_t)G.c.pk_poll_s * 1000u;
    pk_refresh(&ch);
    if (!ch)
        return;
    if (build_txt()) {
        G.drop = 1;
        return;
    }
    if (G.d.update_record && !G.d.update_record(G.reg, NULL, 0, (uint16_t)G.txtlen, G.txt, 0))
        wb_log("pk file changed: TXT updated (%d bytes, pk %s)", G.txtlen, G.pk[0] ? "present" : "absent");
    else
        G.drop = 1; /* re-register with the new TXT */
}

/* heartbeat for the guard's hang watchdog (as airplayd and wlcpd): "<counter>\n" via .new + rename every HB_MS. The loop
 * ticks every TICK_MS; its longest legitimate stall is one connect attempt (connect_timeout_ms + io_timeout_ms, at most 8 s).
 * The DNS-SD calls are synchronous IPC to mdnsd without a timeout: a hung mdnsd stops the heartbeat and the guard restarts us. */
#define HB_MS 2000u
static void heartbeat(uint64_t t)
{
    char tmp[sizeof G.c.heartbeat_path + 8], buf[32];
    int fd, n, ok = 0;
    if (!G.c.heartbeat_path[0] || (G.hb_n && t - G.hb_at < HB_MS))
        return;
    G.hb_at = t;
    G.hb_n++;
    if (snprintf(tmp, sizeof tmp, "%s.new", G.c.heartbeat_path) < (int)sizeof tmp) {
        n = snprintf(buf, sizeof buf, "%llu\n", (unsigned long long)G.hb_n);
        fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            ok = write(fd, buf, (size_t)n) == n;
            if (close(fd) != 0)
                ok = 0;
            if (!ok || rename(tmp, G.c.heartbeat_path) != 0) {
                unlink(tmp);
                ok = 0;
            }
        }
    }
    if (!ok && !G.hb_warned) {
        G.hb_warned = 1;
        wb_log("heartbeat file not written (the guard's hang watchdog will see no heartbeat)");
    } else if (ok)
        G.hb_warned = 0;
}

static int run(void)
{
    int i;
    G.backoff_s = 0;
    G.next_setup = now_ms();
    G.rx_state = -1;
    G.rx_want = 0;
    G.next_rx_poll = 0;
    while (!g_stop) {
        fd_set rs;
        struct timeval tv = {0, TICK_MS * 1000};
        int maxfd = G.sigpipe[0], r;
        uint64_t t = now_ms();
        G.attempted = 0;
        heartbeat(t);
        rx_poll(t);
        if (!G.up && G.rx_want && t >= G.next_setup)
            setup();
        FD_ZERO(&rs);
        FD_SET(G.sigpipe[0], &rs);
#define ADD(ref) \
    if (ref) { \
        int fd_ = G.d.sockfd(ref); \
        if (fd_ >= 0) { \
            FD_SET(fd_, &rs); \
            if (fd_ > maxfd) \
                maxfd = fd_; \
        } \
    }
        ADD(G.reg)
        ADD(G.rec_conn)
        ADD(G.browse)
        for (i = 0; i < MAX_INST; i++)
            ADD(G.in[i].op)
#undef ADD
        r = select(maxfd + 1, &rs, NULL, NULL, &tv);
        if (r < 0 && errno != EINTR) {
            wb_log("select: %s", strerror(errno));
            return 1;
        }
        if (r > 0 && FD_ISSET(G.sigpipe[0], &rs)) {
            char b[16];
            if (read(G.sigpipe[0], b, sizeof b) < 0) {
            }
        }
        if (g_stop)
            break;
        if (g_usr1) {
            g_usr1 = 0;
            if (G.c.test_hooks)
                test_drop();
        }
        if (r > 0) {
#define READY(ref) ((ref) && (fd_ = G.d.sockfd(ref)) >= 0 && FD_ISSET(fd_, &rs))
            int fd_;
            if (READY(G.reg) && process(G.reg))
                G.drop = 1;
            if (!G.drop && READY(G.rec_conn) && process(G.rec_conn))
                G.drop = 1;
            if (!G.drop && READY(G.browse) && process(G.browse))
                G.drop = 1;
            for (i = 0; !G.drop && i < MAX_INST; i++) {
                inst *p = &G.in[i];
                if (READY(p->op) && process(p->op)) {
                    char m[16];
                    masked(p, m, sizeof m);
                    wb_log("phone '%s': lookup connection failed", m);
                    dealloc(&p->op);
                    p->state = ST_DONE;
                }
            }
#undef READY
        }
        if (G.up && G.drop) {
            teardown("connection to mdnsd lost");
            continue;
        }
        if (G.up && G.reg_ok == 1) {
            G.reg_ok = 2;
            G.up_since = now_ms();
            wb_log("registered %s on %s", G.c.service_type, iface_label());
        }
        t = now_ms();
        if (G.up) {
            pk_poll(t);
            for (i = 0; i < MAX_INST; i++)
                if (G.in[i].state != ST_FREE)
                    advance(&G.in[i], t);
        }
    }
    return 0;
}

static void shutdown_all(void)
{
    int i;
    for (i = 0; i < MAX_INST; i++)
        if (G.in[i].state != ST_FREE)
            inst_free(&G.in[i]);
    if (G.d.handle) {
        dealloc(&G.browse);
        dealloc(&G.reg); /* deallocating the registration withdraws the service (goodbye packet) */
        dealloc(&G.rec_conn);
        wb_dnssd_unload(&G.d);
    }
}

/* -n: print what the daemon would use (no identifiers in full) */
static int check_only(void)
{
    char err[200], pi[37], pk[65];
    int i, rc = 0;
    wb_dnssd d;
    printf("config ok: %s on %s port %u, connect %s (%s)\n", G.c.service_type, G.c.interface, G.c.port,
           G.c.connect ? "on" : "off", G.c.ctrl_type);
    printf("TXT keys:");
    for (i = 0; i < G.c.ntxt; i++)
        if (!G.c.txt[i].removed)
            printf(" %s%s", G.c.txt[i].key, G.c.txt[i].kind != WB_TXT_LITERAL ? "(auto)" : "");
    printf("\nrequest: %s\n", G.c.request_line);
    for (i = 0; i < WB_MAX_HEADERS; i++) {
        const char *h = wb_header_template(&G.c, i);
        if (h)
            printf("header %d: %.*s: ...\n", i + 1, (int)(strchr(h, ':') - h), h);
    }
    if (strcmp(G.c.interface, "any") && strcmp(G.c.interface, "localonly") && !if_nametoindex(G.c.interface))
        printf("warning: interface %s not present now\n", G.c.interface);
    if (need_pi()) {
        if (wb_pi_load(G.c.pi_file, 0, pi, err, sizeof err))
            printf("note: %s\n", err);
    }
    if (need_pk()) {
        int r = wb_pk_load(G.c.pk_file, pk, err, sizeof err);
        if (r < 0) {
            printf("error: %s\n", err);
            rc = 1;
        } else if (r == 0)
            printf("note: pk file absent, pk left out of the TXT record\n");
    }
    if (wb_dnssd_load(&d, G.c.dnssd_lib, err, sizeof err))
        printf("warning: %s\n", err);
    else {
        printf("DNS-SD library: %s\n", d.loaded_from);
        wb_dnssd_unload(&d);
    }
    return rc;
}

static int pidfile_write(const char *path)
{
    char buf[32];
    FILE *f = fopen(path, "r");
    long old = 0;
    int fd, n;
    if (f) {
        if (fscanf(f, "%ld", &old) != 1)
            old = 0;
        fclose(f);
        if (old > 0 && old != (long)getpid() && kill((pid_t)old, 0) == 0) {
            fprintf(stderr, "wlcp-bonjour: already running (pid %ld)\n", old);
            return -1;
        }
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

int main(int argc, char **argv)
{
    const char *conf = WB_DEFAULT_CONF;
    char err[200];
    int opt, check = 0, rc;
    struct sigaction sa;
    /* descriptors inherited from the launcher are not ours: closed before anything is opened (review A-S1) */
    for (opt = 3; opt < 256; opt++)
        close(opt);
    while ((opt = getopt(argc, argv, "c:n")) != -1) {
        if (opt == 'c')
            conf = optarg;
        else if (opt == 'n')
            check = 1;
        else {
            fprintf(stderr, "usage: wlcp-bonjour [-c config] [-n]\n");
            return 2;
        }
    }
    wb_conf_defaults(&G.c);
    if (wb_conf_load(&G.c, conf, err, sizeof err) || wb_conf_check(&G.c, err, sizeof err)) {
        fprintf(stderr, "wlcp-bonjour: %s: %s\n", conf, err);
        return 1;
    }
    if (check)
        return check_only();
    if (pipe(G.sigpipe)) {
        perror("pipe");
        return 1;
    }
    fcntl(G.sigpipe[0], F_SETFL, O_NONBLOCK);
    fcntl(G.sigpipe[1], F_SETFL, O_NONBLOCK);
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGUSR1, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    if (wb_log_open(G.c.log_path, G.c.log_cap_kb, WB_LOG_FLOOR_KB)) {
        fprintf(stderr, "wlcp-bonjour: cannot open log %s\n", G.c.log_path);
        return 1;
    }
    wb_log_set_verbose(G.c.verbose);
    if (pidfile_write(G.c.pid_path)) {
        wb_log("pid file %s: not written (already running?)", G.c.pid_path);
        return 1;
    }
    wb_log("start: pid %ld, %s on %s, connect %s", (long)getpid(), G.c.service_type, G.c.interface,
           G.c.connect ? "on" : "off");
    rc = run();
    shutdown_all();
    wb_log("stop");
    wb_log_close();
    if (G.c.heartbeat_path[0])
        unlink(G.c.heartbeat_path);
    unlink(G.c.pid_path);
    return rc;
}
