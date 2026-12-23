/* SPDX-License-Identifier: GPL-3.0-or-later
 * Host tests for the wlcpd daemon: configuration, logging, MFi signer against a register-level fake device, the phase state
 * machine (in memory, fake clock) and the whole daemon through the TCP bridge against a simulated phone (the daemon runs in a
 * forked child with the same wlcpd_run as the real binary). All identifiers, names and passphrases below are made up. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../iap2_auth.h"
#include "../iap2_ident.h"
#include "../iap2_link.h"
#include "../iap2_msg.h"
#include "../mfi_signer.h"
#include "../wlcp_app.h"
#include "../wlcp_btphone.h"
#include "../wlcp_conf.h"
#include "../wlcp_log.h"
#include "../wlcp_phase.h"
#include "../wlcp_wifi_rt.h"
#include "../wlcpd_core.h"
#include "rg_mailbox.h"

static int g_fail, g_checks;
#define CHECK(c) \
    do { \
        g_checks++; \
        if (!(c)) { \
            g_fail++; \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
        } \
    } while (0)

#define TEST_PASS "tp-Sekret-9137xq"
#define TEST_SSID "TestNet-4242"
#define TEST_SERIAL "SER-TEST-0001"
#define TEST_BT "AA:BB:CC:00:11:22"

static char g_dir[128];
static uint32_t g_now;   /* fake clock (memory mode) */
static int g_fake_clock; /* 1 = tnow() returns g_now */

static uint32_t real_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}
static uint32_t tnow(void) { return g_fake_clock ? g_now : real_ms(); }
static void msleep(unsigned ms)
{
    struct timespec ts = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

static char *slurp(const char *path)
{
    FILE *f = fopen(path, "rb");
    char *b;
    long n;
    if (!f) {
        b = malloc(1);
        b[0] = 0;
        return b;
    }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc((size_t)n + 1);
    n = (long)fread(b, 1, (size_t)n, f);
    b[n] = 0;
    fclose(f);
    return b;
}
static int file_has(const char *path, const char *needle)
{
    char *b = slurp(path);
    int r = strstr(b, needle) != NULL;
    free(b);
    return r;
}
static long file_size(const char *path)
{
    struct stat st;
    return stat(path, &st) ? -1 : (long)st.st_size;
}
static const char *P(const char *name)
{
    static char b[8][300];
    static int i;
    i = (i + 1) & 7;
    snprintf(b[i], sizeof b[i], "%s/%s", g_dir, name);
    return b[i];
}
static int wait_log(const char *path, const char *needle, unsigned ms)
{
    uint32_t end = real_ms() + ms;
    do {
        if (file_has(path, needle))
            return 1;
        msleep(10);
    } while ((int32_t)(end - real_ms()) > 0);
    return 0;
}

/* ---------- fake signer ---------- */
#define FAKE_CERT_LEN 908
static int fk_cert(void *c, uint8_t *buf, size_t cap, size_t *len)
{
    size_t i;
    (void)c;
    if (cap < FAKE_CERT_LEN)
        return -1;
    for (i = 0; i < FAKE_CERT_LEN; i++)
        buf[i] = (uint8_t)(i * 7 + 3);
    *len = FAKE_CERT_LEN;
    return 0;
}
static void fk_sig_ref(const uint8_t *ch, size_t n, uint8_t *sig)
{
    size_t i;
    for (i = 0; i < 128; i++)
        sig[i] = (uint8_t)(ch[i % n] ^ (i * 13 + 5));
}
static int g_signer_fail;
static int fk_sign(void *c, const uint8_t *ch, size_t n, uint8_t *sig, size_t cap, size_t *len)
{
    (void)c;
    if (g_signer_fail || cap < 128 || n == 0)
        return -1;
    fk_sig_ref(ch, n, sig);
    *len = 128;
    return 0;
}
static const iap2_signer g_fake = {NULL, fk_cert, fk_sign};

/* ---------- fake MFi register device ---------- */
typedef struct {
    unsigned lock_busy, wr_nack_20, rd_nack_status, rd_nack_cert, err_sign;
    int err_forever, rd_nack_all, lock_never;
    int lock_hang, io_hang; /* the operation blocks (a stuck bus owner) until the limit it was given, then fails */
    unsigned limit, limit_calls, unlimited_ops, max_limit;
    uint8_t ver[4];
    unsigned siglen;
    unsigned locks, unlocks, sleeps, violations, status_reads, sign_starts;
    int locked;
    uint32_t now;
    uint8_t chal[20];
    int have_chal;
    uint8_t status, sig[128];
    unsigned busy_left;
    struct {
        char w;
        uint8_t reg;
        unsigned len;
    } ops[200];
    unsigned nops;
} fdev;
static fdev g_fd;

static void fd_reset(fdev *d)
{
    memset(d, 0, sizeof *d);
    d->ver[0] = 3, d->ver[1] = 1, d->ver[2] = 2, d->ver[3] = 0;
    d->siglen = 128;
}
static uint8_t fd_cert_byte(size_t i) { return (uint8_t)(i * 5 + 1); }
static void fd_sig_ref(const uint8_t *ch, uint8_t *sig)
{
    size_t i;
    for (i = 0; i < 128; i++)
        sig[i] = (uint8_t)(ch[i % 20] ^ (i * 11 + 3));
}
/* a blocking devctl: time passes up to the limit the signer armed (as TimerTimeout does), or 60 s without one */
static int fd_block(fdev *d)
{
    d->now += d->limit ? d->limit : 60000;
    return -1;
}
/* every operation consumes the armed limit */
static unsigned fd_take_limit(fdev *d)
{
    unsigned l = d->limit;
    if (!l)
        d->unlimited_ops++;
    return l;
}
static void fd_limit(void *c, unsigned ms)
{
    fdev *d = c;
    d->limit = ms;
    d->limit_calls++;
    if (ms > d->max_limit)
        d->max_limit = ms;
}
static int fd_lock(void *c)
{
    fdev *d = c;
    int hang = d->lock_hang;
    fd_take_limit(d);
    if (hang) {
        int r = fd_block(d);
        d->limit = 0;
        return r;
    }
    d->limit = 0;
    if (d->lock_never || d->lock_busy) {
        if (d->lock_busy)
            d->lock_busy--;
        return -1;
    }
    d->locks++;
    d->locked = 1;
    return 0;
}
static void fd_unlock(void *c)
{
    fdev *d = c;
    fd_take_limit(d);
    d->limit = 0;
    d->unlocks++;
    d->locked = 0;
}
static void fd_note(fdev *d, char w, uint8_t reg, size_t len)
{
    fd_take_limit(d);
    if (!d->locked)
        d->violations++;
    if (d->nops < 200) {
        d->ops[d->nops].w = w;
        d->ops[d->nops].reg = reg;
        d->ops[d->nops].len = (unsigned)len;
        d->nops++;
    }
    d->now += 1;
}
static int fd_write(void *c, uint8_t reg, const uint8_t *data, size_t len)
{
    fdev *d = c;
    fd_note(d, 'w', reg, len);
    if (d->io_hang) {
        int r = fd_block(d);
        d->limit = 0;
        return r;
    }
    d->limit = 0;
    if (reg == MFI_REG_CHALLENGE && d->wr_nack_20) {
        d->wr_nack_20--;
        return -1;
    }
    if (reg == MFI_REG_CHALLENGE && len == 22 && data[0] == 0 && data[1] == 20) {
        memcpy(d->chal, data + 2, 20);
        d->have_chal = 1;
    } else if (reg == MFI_REG_CONTROL && len == 1 && data[0] == 1 && d->have_chal) {
        d->sign_starts++;
        fd_sig_ref(d->chal, d->sig);
        d->busy_left = d->rd_nack_status;
        if (d->err_forever || d->err_sign) {
            if (d->err_sign)
                d->err_sign--;
            d->status = 0x80;
        } else
            d->status = 0x10;
    }
    return 0;
}
static int fd_read(void *c, uint8_t reg, uint8_t *buf, size_t len)
{
    fdev *d = c;
    size_t i;
    fd_note(d, 'r', reg, len);
    if (d->io_hang) {
        int r = fd_block(d);
        d->limit = 0;
        return r;
    }
    d->limit = 0;
    if (d->rd_nack_all)
        return -1;
    if (reg == MFI_REG_VERSION && len == 4) {
        memcpy(buf, d->ver, 4);
    } else if (reg == MFI_REG_CERT_LEN) {
        buf[0] = FAKE_CERT_LEN >> 8, buf[1] = FAKE_CERT_LEN & 255;
    } else if (reg >= MFI_REG_CERT_DATA && reg < MFI_REG_CERT_DATA + 8) {
        if (d->rd_nack_cert) {
            d->rd_nack_cert--;
            return -1;
        }
        for (i = 0; i < len; i++)
            buf[i] = fd_cert_byte((size_t)(reg - MFI_REG_CERT_DATA) * 128 + i);
    } else if (reg == MFI_REG_CONTROL) {
        d->status_reads++;
        if (d->busy_left) {
            d->busy_left--;
            return -1;
        }
        buf[0] = d->status;
    } else if (reg == MFI_REG_ERROR) {
        buf[0] = 0x02;
    } else if (reg == MFI_REG_SIG_LEN) {
        buf[0] = (uint8_t)(d->siglen >> 8), buf[1] = (uint8_t)d->siglen;
    } else if (reg == MFI_REG_SIG_DATA) {
        for (i = 0; i < len; i++)
            buf[i] = d->sig[i % 128];
    } else
        return -1;
    return 0;
}
static void fd_sleep(void *c, unsigned ms)
{
    fdev *d = c;
    d->sleeps++;
    d->now += ms;
}
static uint64_t fd_now(void *c) { return ((fdev *)c)->now; }
static mfi_dev fd_dev(fdev *d)
{
    mfi_dev m;
    m.ctx = d;
    m.lock = fd_lock;
    m.unlock = fd_unlock;
    m.write = fd_write;
    m.read = fd_read;
    m.sleep_ms = fd_sleep;
    m.clock.now_ms = fd_now;
    m.clock.ctx = m.ctx;
    m.limit_ms = fd_limit;
    return m;
}

/* ---------- configuration helper ---------- */
static void SETC(wlcp_conf *c, const char *k, const char *v)
{
    char err[160];
    if (wlcp_conf_set(c, k, v, err, sizeof err)) {
        g_fail++;
        printf("  FAIL conf %s: %s\n", k, err);
    }
}
static void tconf(wlcp_conf *c, unsigned port)
{
    char err[160];
    wlcp_conf_defaults(c);
    SETC(c, "name", "Test Unit");
    SETC(c, "model", "TEST-MODEL-9");
    SETC(c, "manufacturer", "Test Maker");
    SETC(c, "serial", TEST_SERIAL);
    SETC(c, "firmware", "1.2.3");
    SETC(c, "hardware", "4.5.6");
    SETC(c, "bt_addr", TEST_BT);
    SETC(c, "wifi_ssid", TEST_SSID);
    SETC(c, "wifi_passphrase", TEST_PASS);
    SETC(c, "wifi_channel", "11");
    SETC(c, "link_detect", "no"); /* the older tests assume no unsolicited detect bytes; the detect mode has its own tests */
    SETC(c, "link_wait_ms", "300");
    SETC(c, "start_port", "7000");
    SETC(c, "start_public_key", "test-public-key-0001");
    SETC(c, "start_source_version", "1.0");
    SETC(c, "start_ip", "fe80::1");
    SETC(c, "retrans_ms", "100");
    SETC(c, "phase_timeout_ms", "4000");
    SETC(c, "link_sync_timeout_ms", "3000");
    SETC(c, "log_level", "debug");
    SETC(c, "log_path", P("wlcpd.log"));
    SETC(c, "pid_path", P("wlcpd.pid"));
    SETC(c, "receiver_gate", P("gate"));
    SETC(c, "bt_phone_path", P("bt-phone"));
    SETC(c, "wifi_chan_min_uptime_ms", "0"); /* the uptime rule has its own tests; the real clock would make the others host dependent */
    SETC(c, "wired_ipod_dev", P("wired-dev/ipod0")); /* the wired guard looks only into the test directory */
    SETC(c, "wired_fs_dir", P("wired-fs"));
    SETC(c, "wired_pps_dir", P("wired-pps"));
    SETC(c, "session_port", "0"); /* the session link has its own tests (on a free port) */
    SETC(c, "session_state_path", P("session-iap2"));
    SETC(c, "bt_release_path", P("bt-release"));
    SETC(c, "heartbeat_path", P("wlcpd.hb"));
    SETC(c, "bt_release_after_auth_ms", "300");
    SETC(c, "app_persist_dir", P("persist")); /* the settings app: no settings, no bt-trusted = today's behaviour (default off) */
    SETC(c, "app_ram_dir", P("ram"));
    SETC(c, "app_ctl_port", "0");
    SETC(c, "rg_mailbox_path", P("wl-rg/latest.bin")); /* the cluster's route guidance mailbox stays in the test directory */
    SETC(c, "rg_sample_flag", P("RG_SAMPLE_ON"));
    SETC(c, "rg_sample_path", P("rg-sample.txt"));
    if (port) {
        char b[16];
        snprintf(b, sizeof b, "%u", port);
        SETC(c, "bridge_port", b);
    }
    CHECK(wlcp_conf_validate(c, err, sizeof err) == 0);
}
static unsigned free_port(void)
{
    struct sockaddr_in sa;
    socklen_t sl = sizeof sa;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    unsigned p;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(fd, (struct sockaddr *)&sa, sizeof sa);
    getsockname(fd, (struct sockaddr *)&sa, &sl);
    p = ntohs(sa.sin_port);
    close(fd);
    return p;
}

/* ---------- simulated phone ---------- */
#define MAXRX 64
typedef struct phone {
    iap2_link l;
    int fd;   /* TCP backend, -1 = memory */
    int eof;
    wlcp_session *sess; /* memory backend */
    uint16_t rid[MAXRX];
    size_t rlen[MAXRX];
    uint8_t rmsg[MAXRX][1200];
    int nrx;
    int drop_tx, drop_rx;
    uint8_t acc[8192];
    size_t acclen;
    unsigned ntx_pkts;
} phone;
static phone g_ph;

/* memory backend: byte chunks are queued and delivered from the run loop (no re-entrant calls between the two links) */
#define QN 256
typedef struct {
    uint8_t *d[QN];
    size_t n[QN];
    unsigned head, cnt;
} chunkq;
static chunkq g_q_to_sess, g_q_to_phone;
static void q_push(chunkq *q, const uint8_t *d, size_t n)
{
    unsigned i = (q->head + q->cnt) % QN;
    if (q->cnt >= QN)
        return;
    q->d[i] = malloc(n);
    memcpy(q->d[i], d, n);
    q->n[i] = n;
    q->cnt++;
}
static int q_pop(chunkq *q, uint8_t **d, size_t *n)
{
    if (!q->cnt)
        return 0;
    *d = q->d[q->head];
    *n = q->n[q->head];
    q->head = (q->head + 1) % QN;
    q->cnt--;
    return 1;
}
static void q_clear(chunkq *q)
{
    uint8_t *d;
    size_t n;
    while (q_pop(q, &d, &n))
        free(d);
}
static void ph_feed(phone *p, const uint8_t *d, size_t n);
static void mem_pump(phone *p)
{
    uint8_t *d;
    size_t n;
    unsigned guard;
    for (guard = 0; guard < 2000 && (g_q_to_sess.cnt || g_q_to_phone.cnt); guard++) {
        while (q_pop(&g_q_to_sess, &d, &n)) {
            wlcp_session_input(p->sess, d, n, g_now);
            free(d);
        }
        while (q_pop(&g_q_to_phone, &d, &n)) {
            ph_feed(p, d, n);
            free(d);
        }
    }
}

static void ph_out(phone *p, const uint8_t *d, size_t n)
{
    p->ntx_pkts++;
    if (p->drop_tx > 0) {
        p->drop_tx--;
        return;
    }
    if (p->sess) {
        q_push(&g_q_to_sess, d, n);
    } else if (p->fd >= 0) {
        size_t off = 0;
        while (off < n) {
            ssize_t w = write(p->fd, d + off, n - off);
            if (w <= 0) {
                if (w < 0 && errno == EINTR)
                    continue;
                p->eof = 1;
                return;
            }
            off += (size_t)w;
        }
    }
}
static void ph_tx_cb(void *c, const uint8_t *d, size_t n) { ph_out(c, d, n); }
static void ph_data_cb(void *c, uint8_t sess, const uint8_t *pl, size_t n)
{
    phone *p = c;
    iap2_msg_view m;
    (void)sess;
    if (p->nrx < MAXRX && n <= sizeof p->rmsg[0] && !iap2_msg_parse(pl, n, &m)) {
        memcpy(p->rmsg[p->nrx], pl, n);
        p->rlen[p->nrx] = n;
        p->rid[p->nrx++] = m.id;
    }
}
static void ph_state_cb(void *c, iap2_link_state st, int why)
{
    (void)c, (void)st, (void)why;
}
static void ph_init(phone *p, unsigned retrans)
{
    iap2_link_params lp;
    iap2_link_cb cb;
    memset(p, 0, sizeof *p);
    p->fd = -1;
    iap2_link_default_params(&lp);
    lp.max_outstanding = 0x7F;
    lp.max_pkt_len = 0xFFFF;
    lp.retrans_ms = (uint16_t)retrans;
    lp.n_sessions = 3;
    lp.sess[0] = (iap2_session_def){1, 0, 2};
    lp.sess[1] = (iap2_session_def){2, 1, 1};
    lp.sess[2] = (iap2_session_def){3, 2, 1};
    cb.ctx = p;
    cb.tx = ph_tx_cb;
    cb.on_data = ph_data_cb;
    cb.on_state = ph_state_cb;
    CHECK(iap2_link_init(&p->l, &lp, &cb, 0x31) == 0);
}
static void ph_free(phone *p)
{
    iap2_link_free(&p->l);
    if (p->fd >= 0)
        close(p->fd);
    p->fd = -1;
}
/* bytes from the daemon; packets are split so that whole packets can be dropped */
static void ph_feed(phone *p, const uint8_t *d, size_t n)
{
    if (p->acclen + n > sizeof p->acc)
        return;
    memcpy(p->acc + p->acclen, d, n);
    p->acclen += n;
    for (;;) {
        size_t tot;
        if (p->acclen < 4)
            return;
        if (p->acc[0] != 0xFF || p->acc[1] != 0x5A) { /* detect echo etc.: pass through */
            iap2_link_input(&p->l, p->acc, p->acclen, tnow());
            p->acclen = 0;
            return;
        }
        tot = (size_t)((p->acc[2] << 8) | p->acc[3]);
        if (tot < IAP2_HDR_LEN || p->acclen < tot)
            return;
        if (p->drop_rx > 0)
            p->drop_rx--;
        else
            iap2_link_input(&p->l, p->acc, tot, tnow());
        memmove(p->acc, p->acc + tot, p->acclen - tot);
        p->acclen -= tot;
    }
}
static void mem_tx(void *c, const uint8_t *d, size_t n)
{
    (void)c;
    q_push(&g_q_to_phone, d, n);
}

static int ph_connect(phone *p, unsigned port)
{
    uint32_t end = real_ms() + 3000;
    while ((int32_t)(end - real_ms()) > 0) {
        struct sockaddr_in sa;
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        memset(&sa, 0, sizeof sa);
        sa.sin_family = AF_INET;
        sa.sin_port = htons((unsigned short)port);
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (!connect(fd, (struct sockaddr *)&sa, sizeof sa)) {
            p->fd = fd;
            p->eof = 0;
            return 0;
        }
        close(fd);
        msleep(20);
    }
    return -1;
}

typedef int (*cond_fn)(phone *, void *);
/* run the phone for at most ms (real or fake time) until cond is true (NULL = just run); 1 = cond met */
static int ph_run(phone *p, unsigned ms, cond_fn cond, void *arg)
{
    if (p->sess) { /* memory backend: 10 ms steps of the fake clock, session timers included */
        unsigned t;
        for (t = 0; t <= ms; t += 10) {
            mem_pump(p);
            if (cond && cond(p, arg))
                return 1;
            g_now += 10;
            iap2_link_poll(&p->l, g_now);
            wlcp_session_poll(p->sess, g_now);
            mem_pump(p);
            if (wlcp_session_want_close(p->sess)) {
                p->eof = 1;
                wlcp_session_close(p->sess, "test: closed by the daemon");
            }
        }
        return cond ? cond(p, arg) : 0;
    } else {
        uint32_t end = real_ms() + ms;
        for (;;) {
            fd_set rs;
            struct timeval tv = {0, 10000};
            if (cond && cond(p, arg))
                return 1;
            if ((int32_t)(end - real_ms()) <= 0)
                return 0;
            iap2_link_poll(&p->l, real_ms());
            if (p->fd < 0)
                continue;
            FD_ZERO(&rs);
            FD_SET(p->fd, &rs);
            if (select(p->fd + 1, &rs, NULL, NULL, &tv) > 0) {
                uint8_t b[2048];
                ssize_t n = read(p->fd, b, sizeof b);
                if (n > 0)
                    ph_feed(p, b, (size_t)n);
                else if (n == 0 || (errno != EINTR && errno != EAGAIN)) {
                    p->eof = 1;
                    close(p->fd);
                    p->fd = -1;
                }
            }
        }
    }
}
static int ph_count(phone *p, uint16_t id)
{
    int i, n = 0;
    for (i = 0; i < p->nrx; i++)
        n += p->rid[i] == id;
    return n;
}
static int ph_last(phone *p, uint16_t id)
{
    int i;
    for (i = p->nrx - 1; i >= 0; i--)
        if (p->rid[i] == id)
            return i;
    return -1;
}
struct wm {
    uint16_t id;
    int nth;
};
static int c_msg(phone *p, void *a)
{
    struct wm *w = a;
    return ph_count(p, w->id) >= w->nth;
}
static int ph_wait(phone *p, uint16_t id, unsigned ms)
{
    struct wm w = {id, 1};
    return ph_run(p, ms, c_msg, &w);
}
static int ph_wait_n(phone *p, uint16_t id, int nth, unsigned ms)
{
    struct wm w = {id, nth};
    return ph_run(p, ms, c_msg, &w);
}
static int c_eof(phone *p, void *a)
{
    (void)a;
    return p->eof;
}
static int ph_wait_eof(phone *p, unsigned ms) { return ph_run(p, ms, c_eof, NULL); }
static int c_up(phone *p, void *a)
{
    (void)a;
    return iap2_link_get_state(&p->l) == IAP2_LINK_UP;
}
static int ph_wait_up(phone *p, unsigned ms) { return ph_run(p, ms, c_up, NULL); }

static int ph_send(phone *p, const uint8_t *m, int n) { return n > 0 ? iap2_link_send_control(&p->l, m, (size_t)n, tnow()) : -1; }
static int ph_send_id(phone *p, uint16_t id)
{
    uint8_t b[16];
    iap2_wr w;
    iap2_wr_init(&w, b, sizeof b);
    iap2_wr_msg_begin(&w, id);
    return ph_send(p, b, iap2_wr_msg_end(&w));
}
static int ph_send_blob(phone *p, uint16_t id, uint16_t pid, const uint8_t *d, size_t n)
{
    uint8_t b[256];
    iap2_wr w;
    iap2_wr_init(&w, b, sizeof b);
    iap2_wr_msg_begin(&w, id);
    iap2_wr_param(&w, pid, d, n);
    return ph_send(p, b, iap2_wr_msg_end(&w));
}
static const uint8_t CHAL[20] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20};

/* the phone's side up to AuthenticationSucceeded (no Wi-Fi request yet); 1 when every step was answered */
static int ph_to_auth_ok(phone *p, unsigned step_ms)
{
    int ok = 1;
    ph_send_id(p, IAP2_ID_START_IDENTIFICATION);
    ok &= ph_wait(p, IAP2_ID_IDENTIFICATION_INFORMATION, step_ms);
    ph_send_id(p, IAP2_ID_IDENTIFICATION_ACCEPTED);
    ph_send_id(p, IAP2_ID_REQUEST_AUTH_CERTIFICATE);
    ok &= ph_wait(p, IAP2_ID_AUTH_CERTIFICATE, step_ms);
    ph_send_blob(p, IAP2_ID_REQUEST_AUTH_CHALLENGE_RESPONSE, 0, CHAL, sizeof CHAL);
    ok &= ph_wait(p, IAP2_ID_AUTH_RESPONSE, step_ms);
    ph_send_id(p, IAP2_ID_AUTH_SUCCEEDED);
    ph_run(p, 50, NULL, NULL);
    return ok;
}

/* the phone's side of the whole Bluetooth phase up to the Wi-Fi reply; 1 when every step was answered */
static int ph_happy(phone *p, unsigned step_ms)
{
    int ok = 1;
    ph_send_id(p, IAP2_ID_START_IDENTIFICATION);
    ok &= ph_wait(p, IAP2_ID_IDENTIFICATION_INFORMATION, step_ms);
    ph_send_id(p, IAP2_ID_IDENTIFICATION_ACCEPTED);
    ph_send_id(p, IAP2_ID_REQUEST_AUTH_CERTIFICATE);
    ok &= ph_wait(p, IAP2_ID_AUTH_CERTIFICATE, step_ms);
    ph_send_blob(p, IAP2_ID_REQUEST_AUTH_CHALLENGE_RESPONSE, 0, CHAL, sizeof CHAL);
    ok &= ph_wait(p, IAP2_ID_AUTH_RESPONSE, step_ms);
    ph_send_id(p, IAP2_ID_AUTH_SUCCEEDED);
    ph_send_id(p, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    ok &= ph_wait(p, IAP2_ID_ACC_WIFI_CONFIG, step_ms);
    return ok;
}
static int check_ident_msg(phone *p, const wlcp_conf *c)
{
    iap2_ident id;
    int i = ph_last(p, IAP2_ID_IDENTIFICATION_INFORMATION);
    if (i < 0 || iap2_ident_parse(p->rmsg[i], p->rlen[i], &id))
        return 0;
    return !strcmp(id.name, c->name) && !strcmp(id.serial, c->serial) && id.bt.present && id.bt.has_mac &&
           !memcmp(id.bt.mac, c->bt_addr, 6) && id.wifi.present && id.wifi.carplay && id.n_sent == c->n_sent &&
           id.n_recv == c->n_recv && id.sent[0] == 0x5703;
}
static int check_wifi_msg(phone *p, const wlcp_conf *c)
{
    iap2_wifi_cfg w;
    int i = ph_last(p, IAP2_ID_ACC_WIFI_CONFIG);
    if (i < 0 || iap2_wifi_parse_reply(p->rmsg[i], p->rlen[i], &w))
        return 0;
    return !strcmp(w.ssid, c->wifi_ssid) && !strcmp(w.passphrase, c->wifi_pass) && w.security == c->wifi_security &&
           w.channel == c->wifi_channel;
}
static int check_auth_msgs(phone *p)
{
    int ic = ph_last(p, IAP2_ID_AUTH_CERTIFICATE), is = ph_last(p, IAP2_ID_AUTH_RESPONSE);
    iap2_msg_view m;
    iap2_param pr;
    uint8_t cert[FAKE_CERT_LEN], sig[128];
    size_t i;
    if (ic < 0 || is < 0)
        return 0;
    for (i = 0; i < FAKE_CERT_LEN; i++)
        cert[i] = (uint8_t)(i * 7 + 3);
    if (iap2_msg_parse(p->rmsg[ic], p->rlen[ic], &m) || iap2_param_find(m.params, m.params_len, 0, &pr) != 1)
        return 0;
    if (pr.len != FAKE_CERT_LEN || memcmp(pr.data, cert, FAKE_CERT_LEN))
        return 0;
    if (iap2_msg_parse(p->rmsg[is], p->rlen[is], &m) || iap2_param_find(m.params, m.params_len, 0, &pr) != 1)
        return 0;
    fk_sig_ref(CHAL, 20, sig);
    return pr.len == 128 && !memcmp(pr.data, sig, 128);
}

/* ---------- configuration and logging tests ---------- */

static void test_conf(void)
{
    wlcp_conf c;
    char err[200], path[300];
    FILE *f;
    printf("conf\n");
    wlcp_conf_defaults(&c);
    CHECK(c.start_enabled == 0 && c.bridge_port == 57342 && !strcmp(c.bridge_addr, "127.0.0.1"));
    CHECK(!strcmp(c.log_path, "/mnt/ota/wlcp/logs/wlcpd.log") && !strcmp(c.pid_path, "/ramdisk/wlcp/wlcpd.pid"));
    CHECK(c.log_cap_kb == 64 && c.mfi_addr == 0x11 && !strcmp(c.mfi_device, "/dev/i2c8"));
    CHECK(wlcp_conf_validate(&c, err, sizeof err) != 0); /* nothing set: refused */
    /* the example file loads, validates, and holds only placeholders */
    wlcp_conf_defaults(&c);
    CHECK(wlcp_conf_load(&c, "wlcpd.conf.example", err, sizeof err) == 0 || wlcp_conf_load(&c, "../wlcpd.conf.example", err, sizeof err) == 0 ||
          wlcp_conf_load(&c, "wlcpd/wlcpd.conf.example", err, sizeof err) == 0);
    CHECK(wlcp_conf_validate(&c, err, sizeof err) == 0);
    CHECK(!strcmp(c.wifi_pass, "example-passphrase") && !strcmp(c.serial, "EXAMPLE0000000001") && c.start_enabled == 0);
    CHECK(c.n_sent == 2 && c.sent[0] == 0x5703 && c.sent[1] == 0x4301 && c.n_recv == 8 && c.recv[0] == 0x4300);
    /* errors name keys, never values */
    wlcp_conf_defaults(&c);
    CHECK(wlcp_conf_set(&c, "bogus_key", "VALUE-SECRET", err, sizeof err) != 0 && strstr(err, "bogus_key") && !strstr(err, "VALUE-SECRET"));
    CHECK(wlcp_conf_set(&c, "wifi_passphrase", "x", err, sizeof err) == 0);
    CHECK(wlcp_conf_set(&c, "wifi_channel", "999", err, sizeof err) != 0 && !strstr(err, "999"));
    CHECK(wlcp_conf_set(&c, "bt_addr", "not-an-address", err, sizeof err) != 0);
    CHECK(wlcp_conf_set(&c, "link_start", "sideways", err, sizeof err) != 0);
    CHECK(wlcp_conf_set(&c, "send_start_session", "maybe", err, sizeof err) != 0);
    /* validation: passphrase length */
    tconf(&c, 0);
    SETC(&c, "wifi_passphrase", "short");
    CHECK(wlcp_conf_validate(&c, err, sizeof err) != 0 && !strstr(err, "short"));
    SETC(&c, "wifi_security", "none");
    CHECK(wlcp_conf_validate(&c, err, sizeof err) == 0);
    /* start params, id lists, quoting, comments, file errors */
    tconf(&c, 0);
    CHECK(wlcp_conf_set(&c, "start_param", "0x10:u8:7", err, sizeof err) == 0);
    CHECK(wlcp_conf_set(&c, "start_param", "11:str:abc", err, sizeof err) == 0);
    CHECK(wlcp_conf_set(&c, "start_param", "12:hex:0a0b", err, sizeof err) == 0);
    CHECK(wlcp_conf_set(&c, "start_param", "13:none", err, sizeof err) == 0);
    CHECK(wlcp_conf_set(&c, "start_param", "14:u9:1", err, sizeof err) != 0);
    CHECK(wlcp_conf_set(&c, "msgs_sent", "0x5703, 0x4301", err, sizeof err) == 0 && c.n_sent == 2 && c.sent_set);
    snprintf(path, sizeof path, "%s", P("c1.conf"));
    f = fopen(path, "w");
    fputs("# comment\n  name =  \" padded \" \n\nwifi_ssid=a b c\nbogus=1\n", f);
    fclose(f);
    wlcp_conf_defaults(&c);
    CHECK(wlcp_conf_load(&c, path, err, sizeof err) != 0 && strstr(err, "line 5") && strstr(err, "bogus"));
    CHECK(!strcmp(c.name, " padded ") && !strcmp(c.wifi_ssid, "a b c"));
    CHECK(wlcp_conf_load(&c, P("does-not-exist"), err, sizeof err) != 0);
    /* a default-built identification contains the message ids needed for the wireless flow */
    tconf(&c, 0);
    {
        iap2_ident id;
        iap2_wifi_cfg w;
        uint8_t b[1500];
        wlcp_conf_to_ident(&c, &id);
        CHECK(iap2_ident_build(&id, b, sizeof b) > 0);
        CHECK(id.bt.has_mac && id.wifi.carplay && id.wifi.carplay_sub_id == 4 && id.n_sent == 2 && id.sent[0] == 0x5703 && id.sent[1] == 0x4301);
        wlcp_conf_to_wifi(&c, &w);
        CHECK(!strcmp(w.ssid, TEST_SSID) && w.channel == 11 && w.security == IAP2_SEC_WPA2);
        SETC(&c, "send_start_session", "yes");
        c.sent_set = 0;
        wlcp_conf_validate(&c, err, sizeof err);
        CHECK(c.n_sent == 2 && c.sent[1] == 0x4301);
    }
    /* the card's template: no repeated transport sub-parameters 3..5 (iOS 27 reads a void 5 in the wireless component as
     * SupportsThemeAssets: "CarPlay Ultra", luka-dev mib2q-carplay-rgi 5de7216) */
    wlcp_conf_defaults(&c);
    CHECK(c.ident_dup_params == 1);
    CHECK(wlcp_conf_load(&c, "../card/templates/wlcpd.conf", err, sizeof err) == 0 ||
          wlcp_conf_load(&c, "card/templates/wlcpd.conf", err, sizeof err) == 0);
    CHECK(c.ident_dup_params == 0);
    /* the identity lines wlcp-guard adds on the unit */
    SETC(&c, "name", "Test Unit");
    SETC(&c, "model", "TEST-MODEL-9");
    SETC(&c, "manufacturer", "Test Maker");
    SETC(&c, "serial", TEST_SERIAL);
    SETC(&c, "firmware", "1.2.3");
    SETC(&c, "hardware", "4.5.6");
    SETC(&c, "bt_addr", TEST_BT);
    SETC(&c, "wifi_ssid", TEST_SSID);
    {
        iap2_ident id;
        uint8_t b[1500];
        int n, off, seen_wifi = 0, seen_bt = 0;
        wlcp_conf_to_ident(&c, &id);
        n = iap2_ident_build(&id, b, sizeof b);
        CHECK(n > 6);
        /* message: 0x4040 len(2) id(2), then params len(2) id(2) data */
        for (off = 6; n > 6 && off + 4 <= n;) {
            int pl = (b[off] << 8) | b[off + 1], pid = (b[off + 2] << 8) | b[off + 3], so;
            if (pl < 4 || off + pl > n) { CHECK(0); break; }
            if (pid == IAP2_IDP_WIFI_COMPONENT || pid == IAP2_IDP_BT_COMPONENT) {
                int subs = 0;
                for (so = off + 4; so + 4 <= off + pl;) {
                    int sl = (b[so] << 8) | b[so + 1], sid = (b[so + 2] << 8) | b[so + 3];
                    if (sl < 4) break;
                    subs |= 1 << (sid & 15);
                    so += sl;
                }
                if (pid == IAP2_IDP_WIFI_COMPONENT) { seen_wifi = 1; CHECK(subs == ((1 << 0) | (1 << 1) | (1 << 2) | (1 << 4))); }
                else { seen_bt = 1; CHECK(subs == ((1 << 0) | (1 << 1) | (1 << 2) | (1 << 3))); }
            }
            off += pl;
        }
        CHECK(seen_wifi && seen_bt);
    }
}

static int count_log(const char *path, const char *needle);
static void test_log(void)
{
    char line[200];
    long sz;
    int i;
    printf("log\n");
    CHECK(wlcp_log_open(P("l1.log"), 128 * 1024, WL_DEBUG, 0) == 0);
    wlcp_log_add_secret(TEST_PASS);
    wlcp_log_add_secret("abc"); /* too short, ignored */
    wlcp_log(WL_INFO, "before %s after", TEST_PASS);
    wlcp_log(WL_INFO, "keep abc here");
    wlcp_log_set_level(WL_WARN);
    wlcp_log(WL_INFO, "hidden by level");
    wlcp_log(WL_WARN, "shown by level");
    wlcp_log_close();
    CHECK(!file_has(P("l1.log"), TEST_PASS) && file_has(P("l1.log"), "before **************** after"));
    CHECK(file_has(P("l1.log"), "keep abc here") && !file_has(P("l1.log"), "hidden by level") && file_has(P("l1.log"), "shown by level"));
    wlcp_log_clear_secrets();
    /* hard cap: 128 KB at most per file; at the cap the file becomes .1 and a fresh one starts, so the last lines are kept */
    remove(P("l2.log.1"));
    CHECK(wlcp_log_open(P("l2.log"), 1u << 20, WL_DEBUG, 0) == 0); /* request above the maximum: clamped */
    for (i = 0; i < 6000; i++) {
        snprintf(line, sizeof line, "filler line number %d with some text to take space 0123456789012345678901234567890123456789", i);
        wlcp_log(WL_INFO, "%s", line);
    }
    sz = file_size(P("l2.log"));
    wlcp_log_close();
    CHECK(sz > 0 && sz <= 128 * 1024 && file_size(P("l2.log.1")) > 100000 && file_size(P("l2.log.1")) <= 128 * 1024);
    CHECK(wlcp_log_rotations() >= 4 && wlcp_log_dropped() == 0 && !file_has(P("l2.log"), "log full"));
    CHECK(file_has(P("l2.log"), "filler line number 5999 ") && file_has(P("l2.log"), "log rotation") &&
          file_has(P("l2.log.1"), "log rotated: continues in a fresh file"));
    /* rotation impossible (the directory of the log is gone): the old behaviour, one marker and later lines dropped */
    {
        char dsub[400], lsub[420];
        snprintf(dsub, sizeof dsub, "%s", P("rotdir"));
        snprintf(lsub, sizeof lsub, "%s/r.log", dsub);
        mkdir(dsub, 0755);
        CHECK(wlcp_log_open(lsub, 2048, WL_DEBUG, 0) == 0);
        chmod(dsub, 0555); /* rename refused */
        for (i = 0; i < 100; i++)
            wlcp_log(WL_INFO, "line %d 0123456789012345678901234567890123456789", i);
        wlcp_log_close();
        chmod(dsub, 0755);
        CHECK(file_has(lsub, "log full") && wlcp_log_dropped() > 0 && file_size(lsub) <= 2048);
        remove(lsub);
        rmdir(dsub);
    }
    /* an old big log (above half the cap) moves to .1 at open (an older .1 is replaced) and a fresh file starts, so the previous
       run survives; a small one is appended to */
    {
        FILE *f = fopen(P("l2.log.1"), "w");
        if (f) {
            fputs("stale older run\n", f);
            fclose(f);
        }
        f = fopen(P("l2.log"), "w");
        if (f) {
            for (i = 0; i < 1200; i++)
                fprintf(f, "previous run line %04d 0123456789012345678901234567890123456789\n", i);
            fclose(f);
        }
    }
    CHECK(file_size(P("l2.log")) > 64 * 1024);
    CHECK(wlcp_log_open(P("l2.log"), 128 * 1024, WL_INFO, 0) == 0);
    wlcp_log(WL_INFO, "fresh");
    wlcp_log_close();
    CHECK(file_size(P("l2.log")) < 100 && !file_has(P("l2.log"), "previous run"));
    CHECK(file_has(P("l2.log.1"), "previous run line 1199 ") && !file_has(P("l2.log.1"), "stale older run") &&
          file_size(P("l2.log.1")) <= 128 * 1024);
    CHECK(wlcp_log_open(P("l2.log"), 128 * 1024, WL_INFO, 0) == 0);
    wlcp_log(WL_INFO, "second");
    wlcp_log_close();
    CHECK(file_has(P("l2.log"), "fresh") && file_has(P("l2.log"), "second"));
    /* storage rule: refused when less than the floor is free (or the free space cannot be read) */
    CHECK(wlcp_log_open(P("l3.log"), 128 * 1024, WL_INFO, 0x7fffffffu) == -1 && file_size(P("l3.log")) < 0);
    CHECK(wlcp_log_open(P("nodir/deeper/l4.log"), 128 * 1024, WL_INFO, 0) == -1);
    /* hex helper: first N bytes only */
    CHECK(wlcp_log_open(P("l5.log"), 128 * 1024, WL_INFO, 0) == 0);
    {
        uint8_t b[40];
        for (i = 0; i < 40; i++)
            b[i] = (uint8_t)i;
        wlcp_log_hex(WL_INFO, "dump", b, 40, 32);
    }
    wlcp_log_close();
    CHECK(file_has(P("l5.log"), "dump len=40: 00 01 02") && file_has(P("l5.log"), "1f ...") && !file_has(P("l5.log"), " 20 "));
    /* review A-S8: the same line at most once per second, then one summary; other lines are not held */
    CHECK(wlcp_log_open(P("l6.log"), 128 * 1024, WL_INFO, 0) == 0);
    for (i = 0; i < 500; i++) {
        wlcp_log(WL_WARN, "pair-setup from x.x.x.9 refused: flood");
        if (i % 100 == 0)
            wlcp_log(WL_INFO, "other line %d", i);
    }
    CHECK(count_log(P("l6.log"), "refused: flood") == 1 && count_log(P("l6.log"), "other line") == 5);
    {
        struct timespec ts = {1, 100000000L};
        nanosleep(&ts, NULL);
    }
    wlcp_log(WL_INFO, "later line");
    wlcp_log(WL_WARN, "pair-setup from x.x.x.9 refused: flood");
    wlcp_log_close();
    CHECK(file_has(P("l6.log"), "W last message repeated 499 times: pair-setup from x.x.x.9 refused: flood"));
    CHECK(count_log(P("l6.log"), "W pair-setup from x.x.x.9 refused: flood") == 2 && file_has(P("l6.log"), "later line"));
    /* pending summary at close */
    CHECK(wlcp_log_open(P("l7.log"), 128 * 1024, WL_INFO, 0) == 0);
    for (i = 0; i < 3; i++)
        wlcp_log(WL_INFO, "same");
    wlcp_log_close();
    CHECK(count_log(P("l7.log"), "I same") == 1 && file_has(P("l7.log"), "last message repeated 2 times: same"));
}

/* ---------- MFi signer against the register-level fake ---------- */

static void mfi_setup(mfi_signer *s, fdev *d)
{
    mfi_dev dev = fd_dev(d);
    mfi_params mp;
    fd_reset(d);
    mfi_default_params(&mp);
    mfi_signer_init(s, &dev, &mp);
}

static void test_mfi(void)
{
    static mfi_signer s;
    uint8_t cert[2048], sig[256], ref[128];
    size_t n = 0, i;
    iap2_signer is;
    printf("mfi\n");
    CHECK(wlcp_log_open(P("mfi.log"), 128 * 1024, WL_DEBUG, 0) == 0);
    /* certificate: pages, caching, whole sequence inside one lock */
    mfi_setup(&s, &g_fd);
    is = mfi_signer_iface(&s);
    CHECK(is.get_certificate(is.ctx, cert, sizeof cert, &n) == 0 && n == FAKE_CERT_LEN);
    for (i = 0; i < n; i++)
        if (cert[i] != fd_cert_byte(i))
            break;
    CHECK(i == n);
    CHECK(g_fd.locks == 1 && g_fd.unlocks == 1 && g_fd.violations == 0 && !g_fd.locked);
    CHECK(g_fd.ops[0].reg == 0x00 && g_fd.ops[0].len == 4 && g_fd.ops[1].reg == 0x30 && g_fd.ops[1].len == 2);
    CHECK(g_fd.ops[2].reg == 0x31 && g_fd.ops[2].len == 128 && g_fd.ops[8].reg == 0x37 && g_fd.ops[9].reg == 0x38 && g_fd.ops[9].len == 12 && g_fd.nops == 10);
    {
        unsigned before = g_fd.nops;
        CHECK(is.get_certificate(is.ctx, cert, sizeof cert, &n) == 0 && g_fd.nops == before && g_fd.locks == 1); /* cached */
    }
    CHECK(is.get_certificate(is.ctx, cert, 100, &n) != 0); /* buffer too small */
    /* sign: register sequence */
    mfi_setup(&s, &g_fd);
    is = mfi_signer_iface(&s);
    CHECK(is.sign(is.ctx, CHAL, 20, sig, sizeof sig, &n) == 0 && n == 128);
    fd_sig_ref(CHAL, ref);
    CHECK(!memcmp(sig, ref, 128));
    CHECK(g_fd.violations == 0 && g_fd.locks == 1 && g_fd.unlocks == 1);
    CHECK(g_fd.ops[0].reg == 0x00 && g_fd.ops[1].w == 'w' && g_fd.ops[1].reg == 0x20 && g_fd.ops[1].len == 22);
    CHECK(g_fd.ops[2].w == 'w' && g_fd.ops[2].reg == 0x10 && g_fd.ops[2].len == 1);
    CHECK(g_fd.ops[3].w == 'r' && g_fd.ops[3].reg == 0x10 && g_fd.ops[4].reg == 0x11 && g_fd.ops[4].len == 2);
    CHECK(g_fd.ops[5].reg == 0x12 && g_fd.ops[5].len == 128 && g_fd.nops == 6);
    CHECK(g_fd.chal[0] == 1 && g_fd.chal[19] == 20);
    CHECK(is.sign(is.ctx, CHAL, 19, sig, sizeof sig, &n) != 0 && is.sign(is.ctx, CHAL, 21, sig, sizeof sig, &n) != 0); /* 20 bytes only */
    CHECK(g_fd.locks == 1);
    /* busy chip: status reads NACK, then answer; a NACKed write is repeated; lock busy a few times */
    mfi_setup(&s, &g_fd);
    is = mfi_signer_iface(&s);
    g_fd.rd_nack_status = 6;
    g_fd.wr_nack_20 = 3;
    g_fd.lock_busy = 2;
    CHECK(is.sign(is.ctx, CHAL, 20, sig, sizeof sig, &n) == 0 && !memcmp(sig, ref, 128));
    CHECK(g_fd.sleeps >= 11 && g_fd.violations == 0 && g_fd.locks == 1 && g_fd.unlocks == 1 && s.n_retry == 0);
    CHECK(g_fd.status_reads == 7);
    mfi_setup(&s, &g_fd);
    is = mfi_signer_iface(&s);
    g_fd.rd_nack_cert = 4;
    CHECK(is.get_certificate(is.ctx, cert, sizeof cert, &n) == 0 && n == FAKE_CERT_LEN);
    /* lock never obtained: no register access, error, no unlock without lock */
    mfi_setup(&s, &g_fd);
    is = mfi_signer_iface(&s);
    g_fd.lock_never = 1;
    CHECK(is.sign(is.ctx, CHAL, 20, sig, sizeof sig, &n) != 0 && g_fd.nops == 0 && g_fd.unlocks == 0 && s.n_fail == 1);
    /* chip error status on the first attempt: the whole sequence is repeated (new lock), then good */
    mfi_setup(&s, &g_fd);
    is = mfi_signer_iface(&s);
    g_fd.err_sign = 1;
    CHECK(is.sign(is.ctx, CHAL, 20, sig, sizeof sig, &n) == 0 && !memcmp(sig, ref, 128));
    CHECK(s.n_retry == 1 && g_fd.locks == 2 && g_fd.unlocks == 2 && g_fd.sign_starts == 2 && g_fd.violations == 0);
    CHECK(file_has(P("mfi.log"), "chip reports error, status 0x80 error register 0x02") && file_has(P("mfi.log"), "retry 1 of"));
    /* permanent chip error: gives up after the configured attempts, lock released each time */
    mfi_setup(&s, &g_fd);
    is = mfi_signer_iface(&s);
    g_fd.err_forever = 1;
    CHECK(is.sign(is.ctx, CHAL, 20, sig, sizeof sig, &n) != 0);
    CHECK(g_fd.sign_starts == 3 && g_fd.locks == 3 && g_fd.unlocks == 3 && s.n_fail == 1);
    /* unsupported chip generation: refused at once, nothing signed, no retry */
    mfi_setup(&s, &g_fd);
    is = mfi_signer_iface(&s);
    g_fd.ver[0] = 7, g_fd.ver[2] = 3;
    CHECK(is.sign(is.ctx, CHAL, 20, sig, sizeof sig, &n) != 0 && g_fd.sign_starts == 0 && g_fd.locks == 1 && s.n_retry == 0);
    CHECK(file_has(P("mfi.log"), "unsupported coprocessor"));
    /* bus dead: every transaction NACKs; each gives up after its window; unlock still done; total time bounded */
    mfi_setup(&s, &g_fd);
    is = mfi_signer_iface(&s);
    g_fd.rd_nack_all = 1;
    CHECK(is.get_certificate(is.ctx, cert, sizeof cert, &n) != 0 && g_fd.unlocks == g_fd.locks && g_fd.locks >= 1);
    CHECK(g_fd.now < 12000 && g_fd.now >= 2000);
    /* signature length out of range */
    mfi_setup(&s, &g_fd);
    is = mfi_signer_iface(&s);
    g_fd.siglen = 200;
    CHECK(is.sign(is.ctx, CHAL, 20, sig, sizeof sig, &n) != 0);
    mfi_setup(&s, &g_fd);
    is = mfi_signer_iface(&s);
    g_fd.siglen = 0;
    CHECK(is.sign(is.ctx, CHAL, 20, sig, sizeof sig, &n) != 0);
    /* every device operation gets a bound, never above the budget */
    CHECK(g_fd.unlimited_ops == 0 && g_fd.limit_calls > 0 && g_fd.max_limit <= 4000);
    /* stuck bus owner: the lock devctl blocks until its kernel timeout; the call ends within the budget (+ one minimum
     * operation), with no register access and no unlock */
    mfi_setup(&s, &g_fd);
    is = mfi_signer_iface(&s);
    g_fd.lock_hang = 1;
    CHECK(is.sign(is.ctx, CHAL, 20, sig, sizeof sig, &n) != 0 && g_fd.nops == 0 && g_fd.unlocks == 0 && s.n_fail == 1);
    CHECK(g_fd.unlimited_ops == 0 && g_fd.max_limit <= 4000 && g_fd.now <= 4000 + MFI_OP_MIN_MS + 100);
    CHECK(file_has(P("mfi.log"), "bus lock not obtained"));
    /* lock taken, then every transfer blocks: each is cut at what is left of the transaction window / budget */
    mfi_setup(&s, &g_fd);
    is = mfi_signer_iface(&s);
    g_fd.io_hang = 1;
    CHECK(is.get_certificate(is.ctx, cert, sizeof cert, &n) != 0 && g_fd.unlocks == g_fd.locks && g_fd.locks >= 1);
    CHECK(g_fd.unlimited_ops == 0 && g_fd.max_limit <= 2000 && g_fd.now <= 4000 + MFI_OP_MIN_MS + 3 * MFI_UNLOCK_MS + 100);
    CHECK(s.n_fail == 1);
    mfi_setup(&s, &g_fd);
    is = mfi_signer_iface(&s);
    g_fd.io_hang = 1;
    CHECK(is.sign(is.ctx, CHAL, 20, sig, sizeof sig, &n) != 0 && g_fd.unlocks == g_fd.locks && !g_fd.locked);
    CHECK(g_fd.unlimited_ops == 0 && g_fd.now <= 4000 + MFI_OP_MIN_MS + 3 * MFI_UNLOCK_MS + 100);
    wlcp_log_close();
}

/* ---------- runtime Wi-Fi values from uaputl (fake tool) ---------- */

#define RT_SSID "RtNet-7788"
#define RT_PASS "rt-Pass-55xyz"
static char g_fk_dir[300], g_fk_tool[320];

/* Fake uaputl: appends one line to <dir>/<arg>.calls per run, prints <dir>/<arg>.out, hangs when <dir>/<arg>.hang exists, exits 3
 * when <dir>/<arg>.exit exists (after printing), exits 9 when there is no .out file. Any call that is not exactly one argument, or is "sys_config", leaves FORBIDDEN behind. */
static void fk_setup(void)
{
    FILE *f;
    snprintf(g_fk_dir, sizeof g_fk_dir, "%s/fake", g_dir);
    mkdir(g_fk_dir, 0700);
    snprintf(g_fk_tool, sizeof g_fk_tool, "%s/uaputl", g_fk_dir);
    f = fopen(g_fk_tool, "w");
    if (!f) {
        g_fail++;
        return;
    }
    fprintf(f,
            "#!/bin/sh\n"
            "D=%s\n"
            "if [ $# -ne 1 ] || [ \"$1\" = sys_config ]; then : > \"$D/FORBIDDEN\"; exit 99; fi\n"
            "echo x >> \"$D/$1.calls\"\n"
            "if [ -f \"$D/$1.hang\" ]; then exec sleep 30; fi\n"
            "[ -f \"$D/$1.slow\" ] && sleep 0.4\n"
            "[ -f \"$D/$1.out\" ] || exit 9\n"
            "cat \"$D/$1.out\"\n"
            "[ -f \"$D/$1.exit\" ] && exit 3\n"
            "exit 0\n",
            g_fk_dir);
    fclose(f);
    chmod(g_fk_tool, 0700);
    { /* the first run of a new script can take longer than the 300 ms per call the tests allow (the host checks it once) */
        char cmd[400];
        snprintf(cmd, sizeof cmd, "%s warmup >/dev/null 2>&1", g_fk_tool);
        if (system(cmd)) {
        }
    }
}
static void fk_file(const char *arg, const char *ext, const char *content)
{
    char p[400];
    FILE *f;
    snprintf(p, sizeof p, "%s/%s.%s", g_fk_dir, arg, ext);
    if (!content) {
        unlink(p);
        return;
    }
    f = fopen(p, "w");
    if (f) {
        fputs(content, f);
        fclose(f);
    }
}
static void fk_out(const char *arg, const char *content) { fk_file(arg, "out", content); }
/* runs of the fake for arg since the last fk_calls_reset(arg) */
static int fk_calls(const char *arg)
{
    char p[400];
    FILE *f;
    int n = 0, ch;
    snprintf(p, sizeof p, "%s/%s.calls", g_fk_dir, arg);
    f = fopen(p, "r");
    if (!f)
        return 0;
    while ((ch = fgetc(f)) != EOF)
        n += ch == '\n';
    fclose(f);
    return n;
}
static void fk_calls_reset(const char *arg) { fk_file(arg, "calls", NULL); }
static void fk_good(void)
{
    const char *a[] = {"sys_cfg_ssid", "sys_cfg_wpa_passphrase", "sys_cfg_channel", "sys_cfg_protocol"};
    unsigned i;
    for (i = 0; i < 4; i++) {
        fk_file(a[i], "hang", NULL);
        fk_file(a[i], "exit", NULL);
    }
    fk_out("sys_cfg_ssid", "SSID = " RT_SSID "\n");
    fk_out("sys_cfg_wpa_passphrase", "WPA passphrase = " RT_PASS "\n");
    fk_out("sys_cfg_channel", "Mode    = Manual\nChannel = 11\nsecondary channel is below primary channel\n");
    fk_out("sys_cfg_protocol", "PROTOCOL = WPA2 \nKeyMgmt = PSK\n");
    fk_file("sta_list", "hang", NULL);
    fk_file("sta_list", "exit", NULL);
    fk_out("sta_list", "Number of STA = 0\n\n");
}
/* uaputl sta_list as the unit prints it, with one station block per station (placeholder MAC addresses that must never reach a log) */
#define FK_MAC1 "02:5A:5A:00:00:01"
#define FK_MAC2 "02:5A:5A:00:00:02"
static const char STA1[] = "Number of STA = 1\n\nSTA 1 information:\n=====================\nMAC Address: " FK_MAC1
                           "\nPower mfg status: active\nRssi : -36 dBm\n\n";
static const char STA2[] = "Number of STA = 2\n\nSTA 1 information:\n=====================\nMAC Address: " FK_MAC1
                           "\nPower mfg status: active\nRssi : -36 dBm\n\nSTA 2 information:\n=====================\nMAC Address: " FK_MAC2
                           "\nPower mfg status: active\nRssi : -50 dBm\n\n";
static int count_in(const char *path, const char *needle)
{
    char *b = slurp(path), *q = b;
    int n = 0;
    while ((q = strstr(q, needle)) != NULL) {
        n++;
        q += strlen(needle);
    }
    free(b);
    return n;
}
static void rt_conf(wlcp_conf *c)
{
    wlcp_conf_defaults(c);
    SETC(c, "wifi_source", "uaputl");
    SETC(c, "uaputl_path", g_fk_tool);
    SETC(c, "uaputl_timeout_ms", "300");
}

/* the bt-phone line; the optional tail " wifi_ts_ms=N" and " mac=.." goes to g_btp_wts / g_btp_mac ("" / 0 when absent) */
static unsigned long long g_btp_wts;
static int g_btp_have_wts;
static char g_btp_mac[32];
static int read_btp(char *bt, char *id, unsigned long long *ts)
{
    char *b = slurp(P("bt-phone"));
    int n = 0, r, k = 0;
    bt[0] = id[0] = 0;
    *ts = 0;
    g_btp_wts = 0;
    g_btp_have_wts = 0;
    g_btp_mac[0] = 0;
    r = sscanf(b, "v=1 bt=%31s id=%127s ts_ms=%llu%n", bt, id, ts, &n);
    if (r == 3 && sscanf(b + n, " wifi_ts_ms=%llu%n", &g_btp_wts, &k) == 1) {
        g_btp_have_wts = 1;
        n += k;
    }
    if (r == 3 && !strncmp(b + n, " mac=", 5) && sscanf(b + n, " mac=%17[0-9a-f:]%n", g_btp_mac, &k) == 1)
        n += k;
    r = r == 3 && b[n] == '\n' && b[n + 1] == 0;
    free(b);
    return r;
}

static void test_wifi_rt(void)
{
    wlcp_conf c;
    iap2_wifi_cfg w;
    char why[120], err[160], bigbuf[5200];
    uint32_t t0;
    printf("wifi runtime (uaputl)\n");
    fk_setup();
    rt_conf(&c);
    CHECK(c.wifi_from_uaputl);

    /* validation: nothing static needed, security is read from the unit */
    SETC(&c, "name", "N");
    SETC(&c, "model", "M");
    SETC(&c, "manufacturer", "X");
    SETC(&c, "serial", "S1");
    SETC(&c, "firmware", "1");
    SETC(&c, "hardware", "1");
    SETC(&c, "bt_addr", TEST_BT);
    CHECK(wlcp_conf_validate(&c, err, sizeof err) == 0);
    {
        wlcp_conf d;
        wlcp_conf_defaults(&d);
        CHECK(!d.wifi_from_uaputl && !strcmp(d.uaputl_path, "/mnt/app/armle/sbin/uaputl") && !strcmp(d.uaputl_ssid_label, "SSID") &&
              !strcmp(d.uaputl_pass_label, "WPA passphrase") && d.uaputl_timeout_ms == 2000);
        SETC(&d, "name", "N");
        SETC(&d, "model", "M");
        SETC(&d, "manufacturer", "X");
        SETC(&d, "serial", "S1");
        SETC(&d, "firmware", "1");
        SETC(&d, "hardware", "1");
        SETC(&d, "bt_addr", TEST_BT);
        CHECK(wlcp_conf_validate(&d, err, sizeof err) != 0); /* config mode still needs ssid and channel */
        CHECK(wlcp_conf_set(&d, "wifi_source", "config", err, sizeof err) == 0 && !d.wifi_from_uaputl);
        CHECK(wlcp_conf_set(&d, "wifi_source", "magic", err, sizeof err) != 0);
        CHECK(wlcp_conf_set(&d, "uaputl_path", "uaputl", err, sizeof err) != 0);
        CHECK(wlcp_conf_set(&d, "uaputl_path", "/bin/uaputl; reboot", err, sizeof err) != 0);
        CHECK(wlcp_conf_set(&d, "uaputl_path", "/bin/$(x)", err, sizeof err) != 0);
        CHECK(wlcp_conf_set(&d, "uaputl_path", "/bin/a b", err, sizeof err) != 0);
        CHECK(wlcp_conf_set(&d, "uaputl_path", "/opt/x-1/uaputl.sh", err, sizeof err) == 0);
        CHECK(wlcp_conf_set(&d, "uaputl_timeout_ms", "5", err, sizeof err) != 0);
        CHECK(d.wifi_join_watch_ms == 30000);
        CHECK(wlcp_conf_set(&d, "wifi_join_watch_ms", "0", err, sizeof err) == 0 && d.wifi_join_watch_ms == 0);
        CHECK(wlcp_conf_set(&d, "wifi_join_watch_ms", "600001", err, sizeof err) != 0);
        CHECK(wlcp_conf_set(&d, "uaputl_ssid_label", "Network name", err, sizeof err) == 0 && !strcmp(d.uaputl_ssid_label, "Network name"));
    }

    /* happy path: exact values, the trailing blank of PROTOCOL trimmed, passphrase kept as is */
    fk_good();
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == 0);
    CHECK(!strcmp(w.ssid, RT_SSID) && !strcmp(w.passphrase, RT_PASS) && w.security == IAP2_SEC_WPA2 && w.channel == 11 && !w.has_bssid);
    fk_out("sys_cfg_wpa_passphrase", "WPA passphrase =  pw with  blanks 99 \r\n");
    fk_out("sys_cfg_ssid", "SSID = My Net = 2\r\n");
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == 0 && !strcmp(w.passphrase, " pw with  blanks 99 ") && !strcmp(w.ssid, "My Net = 2"));
    /* a configured BSSID is passed through */
    SETC(&c, "wifi_bssid", "00:11:22:33:44:77");
    fk_good();
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == 0 && w.has_bssid && w.bssid[5] == 0x77);

    /* labels: exact label wins over other lines; a missing label is accepted only with exactly one " = " line */
    fk_out("sys_cfg_ssid", "Other = x\nSSID = " RT_SSID "\n");
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == 0 && !strcmp(w.ssid, RT_SSID));
    fk_out("sys_cfg_ssid", "Name = " RT_SSID "\nsome note\n");
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == 0 && !strcmp(w.ssid, RT_SSID));
    fk_out("sys_cfg_ssid", "Name = " RT_SSID "\nOther = b\n");
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == -1 && why[0] && !strstr(why, RT_SSID));
    CHECK(w.ssid[0] == 0 && w.passphrase[0] == 0); /* nothing half filled is left behind */
    fk_out("sys_cfg_ssid", "no separator here\n");
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == -1);
    fk_out("sys_cfg_ssid", "SSID = \n");
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == -1 && strstr(why, "empty"));
    fk_out("sys_cfg_ssid", "SSID = 123456789012345678901234567890123\n");
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == -1);
    fk_good();

    /* passphrase length */
    fk_out("sys_cfg_wpa_passphrase", "WPA passphrase = short77\n");
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == -1 && !strstr(why, "short77") && strstr(why, "8..63"));
    /* 64 hex digits: the raw PSK as the unit's uaputl reports it, taken as it is */
    fk_out("sys_cfg_wpa_passphrase", "WPA passphrase = 0123456789abcdefABCDEF0123456789012345678901234567890123456789ab\n");
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == 0 && strlen(w.passphrase) == 64 &&
          !strcmp(w.passphrase, "0123456789abcdefABCDEF0123456789012345678901234567890123456789ab"));
    /* 64 characters that are not all hex: refused */
    fk_out("sys_cfg_wpa_passphrase", "WPA passphrase = 0123456789012345678901234567890123456789012345678901234567890xyz\n");
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == -1 && strstr(why, "64 hex"));
    fk_out("sys_cfg_wpa_passphrase", "WPA passphrase = 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0\n");
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == -1);
    /* open network: no passphrase needed (and not even asked for) */
    fk_out("sys_cfg_wpa_passphrase", "WPA passphrase = short77\n");
    fk_out("sys_cfg_protocol", "PROTOCOL = OPEN\n");
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == 0 && w.security == IAP2_SEC_NONE && w.passphrase[0] == 0);
    fk_out("sys_cfg_protocol", "PROTOCOL = WPA \n");
    fk_out("sys_cfg_wpa_passphrase", "WPA passphrase = " RT_PASS "\n");
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == 0 && w.security == IAP2_SEC_WPA);
    fk_out("sys_cfg_protocol", "PROTOCOL = WPA3\n");
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == 0 && w.security == IAP2_SEC_WPA3);
    fk_out("sys_cfg_protocol", "PROTOCOL = WPA3T\n");
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == 0 && w.security == IAP2_SEC_WPA3_TRANSITION);
    fk_out("sys_cfg_protocol", "PROTOCOL = WPA2-Enterprise\n");
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == -1);
    fk_good();

    /* channel */
    fk_out("sys_cfg_channel", "Mode    = Auto\nChannel = 0\n");
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == -1);
    fk_out("sys_cfg_channel", "Mode    = Manual\nChannel = 6 \n");
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == 0 && w.channel == 6);
    fk_good();

    /* non-zero exit, missing tool, hang (timeout), over-long output */
    fk_file("sys_cfg_ssid", "exit", "1");
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == -1 && strstr(why, "exit") && !strstr(why, RT_SSID));
    fk_good();
    fk_file("sys_cfg_wpa_passphrase", "hang", "1");
    t0 = real_ms();
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == -1 && strstr(why, "timeout"));
    CHECK(real_ms() - t0 < 2500);
    fk_good();
    memset(bigbuf, 'A', sizeof bigbuf);
    memcpy(bigbuf, "SSID = ", 7);
    bigbuf[sizeof bigbuf - 1] = 0;
    fk_out("sys_cfg_ssid", bigbuf);
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == -1 && strstr(why, "too long"));
    fk_good();
    {
        wlcp_conf x = c;
        snprintf(x.uaputl_path, sizeof x.uaputl_path, "%s/nonexistent", g_fk_dir);
        CHECK(wlcp_wifi_rt_read(&x, &w, why, sizeof why) == -1);
    }
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == 0);
    {
        char p[400];
        snprintf(p, sizeof p, "%s/FORBIDDEN", g_fk_dir);
        CHECK(access(p, F_OK) != 0); /* never "sys_config", never without exactly one argument */
    }
    /* the start-session builder: the last values for the wireless group, or no group */
    {
        iap2_carplay_start st;
        wlcp_conf_to_start_rt(&c, &w, &st);
        CHECK(st.has_wireless && !strcmp(st.ssid, RT_SSID) && !strcmp(st.passphrase, RT_PASS) && st.channel == 11);
        wlcp_conf_to_start_rt(&c, NULL, &st);
        CHECK(!st.has_wireless);
    }
    /* station count (uaputl sta_list): only "Number of STA = N"; nothing of a station block reaches the caller */
    {
        unsigned n = 99;
        fk_out("sta_list", "Number of STA = 0\n\n");
        CHECK(wlcp_wifi_rt_stations(&c, &n, why, sizeof why) == 0 && n == 0);
        fk_out("sta_list", STA2);
        CHECK(wlcp_wifi_rt_stations(&c, &n, why, sizeof why) == 0 && n == 2);
        fk_out("sta_list", "  Number of STA   =   1 \r\nMAC Address: " FK_MAC1 "\n");
        CHECK(wlcp_wifi_rt_stations(&c, &n, why, sizeof why) == 0 && n == 1);
        n = 77;
        fk_out("sta_list", "MAC Address: " FK_MAC1 "\n");
        CHECK(wlcp_wifi_rt_stations(&c, &n, why, sizeof why) == -1 && n == 77 && strstr(why, "no station count") && !strstr(why, "02:5A"));
        fk_out("sta_list", "Number of STA = x\n");
        CHECK(wlcp_wifi_rt_stations(&c, &n, why, sizeof why) == -1 && n == 77);
        fk_out("sta_list", "Number of STA = -1\n");
        CHECK(wlcp_wifi_rt_stations(&c, &n, why, sizeof why) == -1 && n == 77);
        fk_out("sta_list", "Number of STA = 3 stations\n");
        CHECK(wlcp_wifi_rt_stations(&c, &n, why, sizeof why) == -1 && n == 77);
        fk_out("sta_list", "Rssi = 1\n"); /* the single " = " line rule of the other readers does not apply here */
        CHECK(wlcp_wifi_rt_stations(&c, &n, why, sizeof why) == -1 && n == 77);
        fk_file("sta_list", "exit", "1");
        fk_out("sta_list", STA1);
        CHECK(wlcp_wifi_rt_stations(&c, &n, why, sizeof why) == -1 && strstr(why, "exit"));
        fk_file("sta_list", "exit", NULL);
        fk_file("sta_list", "hang", "1");
        CHECK(wlcp_wifi_rt_stations(&c, &n, why, sizeof why) == -1 && strstr(why, "timeout"));
        fk_good();
    }
    /* the IPv4 state of an interface: yes for the loopback, no for a name that does not exist (the address is never returned) */
    CHECK(wlcp_if_has_ipv4("lo0") == 1 || wlcp_if_has_ipv4("lo") == 1);
    CHECK(wlcp_if_has_ipv4("wlcpnone9") == 0);
    {
        char p[400];
        snprintf(p, sizeof p, "%s/FORBIDDEN", g_fk_dir);
        CHECK(access(p, F_OK) != 0);
    }
}

/* ---------- phase state machine in memory (fake clock) ---------- */

typedef struct {
    wlcp_conf c;
    wlcp_session s;
    wlcp_rg rg; /* the session link's route guidance mailbox (session transport only) */
    int gate;
    uint64_t up_base; /* injected system uptime = up_base + g_now (fake clock) */
    char logp[300];
} mrig;
static mrig g_mr;
static int mem_gate(void *c) { return ((mrig *)c)->gate; }
/* the settings app hooks of the next mem_open (NULL = none, as the daemon without the app) */
static int (*g_mem_policy)(void *, const char *);
static void (*g_mem_note)(void *, const char *);
static int g_pol_allow, g_pol_calls;
static char g_pol_bt[20], g_note[24];
static int pol_cb(void *c, const char *bt)
{
    (void)c;
    g_pol_calls++;
    snprintf(g_pol_bt, sizeof g_pol_bt, "%s", bt);
    return g_pol_allow;
}
static void note_cb(void *c, const char *code)
{
    (void)c;
    snprintf(g_note, sizeof g_note, "%s", code);
}
static uint64_t mem_uptime(void *c) { return ((mrig *)c)->up_base + g_now; }
static int g_mem_n;

/* airplayd's session file as the next mem_open sees it (env.ap_session), NULL = no watch */
static int (*g_mem_aps)(void *, char *, size_t);
static int g_aps_st; /* 0 none, 1 offered, 2 up, -1 unreadable */
static char g_aps_id[40];
static int aps_cb(void *c, char *id, size_t cap)
{
    (void)c;
    snprintf(id, cap, "%s", g_aps_st > 0 ? g_aps_id : "");
    return g_aps_st;
}
static void aps_set(int st, const char *id)
{
    g_aps_st = st;
    snprintf(g_aps_id, sizeof g_aps_id, "%s", id ? id : "");
}
static int g_mem_transport; /* WLCP_TR_* of the next mem_open */
static void mem_open(mrig *r, const char *mod_k, const char *mod_v, int phone_start)
{
    wlcp_env env;
    iap2_signer sg = g_fake;
    char err[100];
    memset(&env, 0, sizeof env);
    g_fake_clock = 1;
    g_now = 1000;
    memset(r, 0, sizeof *r);
    tconf(&r->c, 0);
    if (mod_k)
        SETC(&r->c, mod_k, mod_v);
    wlcp_conf_validate(&r->c, err, sizeof err);
    snprintf(r->logp, sizeof r->logp, "%s", P("mem.log"));
    snprintf(r->logp, sizeof r->logp, "%s/mem%d.log", g_dir, ++g_mem_n);
    wlcp_log_open(r->logp, 128 * 1024, WL_DEBUG, 0);
    wlcp_conf_register_secrets(&r->c);
    env.ctx = r;
    env.tx = mem_tx;
    env.gate_ready = mem_gate;
    env.uptime.now_ms = mem_uptime;
    env.uptime.ctx = r;
    env.policy = g_mem_policy;
    env.note = g_mem_note;
    env.ap_session = g_mem_aps;
    r->up_base = 1000000000ull; /* long up: the uptime rule is satisfied unless a test sets it */
    wlcp_session_init(&r->s, &r->c, &sg, &env);
    wlcp_session_set_transport(&r->s, g_mem_transport);
    wlcp_rg_init(&r->rg, &r->c);
    if (g_mem_transport == WLCP_TR_SESSION)
        wlcp_session_set_rg(&r->s, &r->rg);
    ph_init(&g_ph, 100);
    g_ph.sess = &r->s;
    /* the phone inside the AirPlay session runs zero-ack too (it takes our Wi-Fi values; nothing is lost below it) */
    g_ph.l.zero_ack = g_mem_transport == WLCP_TR_SESSION;
    CHECK(wlcp_session_open(&r->s, 0x0F, g_now) == 0);
    if (phone_start)
        iap2_link_start(&g_ph.l, g_now);
}
static void mem_close(mrig *r)
{
    wlcp_session_close(&r->s, "test end");
    q_clear(&g_q_to_sess);
    q_clear(&g_q_to_phone);
    ph_free(&g_ph);
    wlcp_log_close();
    wlcp_log_clear_secrets();
}
/* bring the link up in memory and the phone through identification + auth, optionally further */
static int mem_to_auth_done(mrig *r)
{
    (void)r;
    return ph_wait_up(&g_ph, 1000) && ph_happy(&g_ph, 500);
}

static int g_gone_notes; /* E_PHONE_GONE for the status file */
static void gone_note(void *c, const char *code)
{
    (void)c;
    g_gone_notes += !strcmp(code, "E_PHONE_GONE");
}

static void test_phase_memory(void)
{
    mrig *r = &g_mr;
    uint8_t cert[8], big[40];
    int i;
    printf("phase (memory)\n");

    /* 1. happy path, phone first; phases in order */
    mem_open(r, NULL, NULL, 1);
    CHECK(wlcp_session_phase(&r->s) == WP_LINK_SYNC);
    CHECK(ph_wait_up(&g_ph, 500));
    CHECK(wlcp_session_phase(&r->s) == WP_IDENT_WAIT);
    ph_send_id(&g_ph, IAP2_ID_START_IDENTIFICATION);
    CHECK(ph_wait(&g_ph, IAP2_ID_IDENTIFICATION_INFORMATION, 300));
    CHECK(check_ident_msg(&g_ph, &r->c));
    CHECK(wlcp_session_phase(&r->s) == WP_IDENT_WAIT);
    ph_send_id(&g_ph, IAP2_ID_IDENTIFICATION_ACCEPTED);
    ph_run(&g_ph, 50, NULL, NULL);
    CHECK(wlcp_session_phase(&r->s) == WP_AUTH_WAIT);
    ph_send_id(&g_ph, IAP2_ID_REQUEST_AUTH_CERTIFICATE);
    CHECK(ph_wait(&g_ph, IAP2_ID_AUTH_CERTIFICATE, 300));
    ph_send_blob(&g_ph, IAP2_ID_REQUEST_AUTH_CHALLENGE_RESPONSE, 0, CHAL, 20);
    CHECK(ph_wait(&g_ph, IAP2_ID_AUTH_RESPONSE, 300));
    CHECK(check_auth_msgs(&g_ph));
    CHECK(wlcp_session_phase(&r->s) == WP_AUTH_WAIT);
    ph_send_id(&g_ph, IAP2_ID_AUTH_SUCCEEDED);
    ph_run(&g_ph, 50, NULL, NULL);
    CHECK(wlcp_session_phase(&r->s) == WP_WIFI_WAIT);
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    CHECK(ph_wait(&g_ph, IAP2_ID_ACC_WIFI_CONFIG, 300));
    CHECK(check_wifi_msg(&g_ph, &r->c));
    CHECK(wlcp_session_phase(&r->s) == WP_AVAIL_WAIT);
    CHECK(file_has(r->logp, "phase LINK_SYNC -> IDENT_WAIT") && file_has(r->logp, "phase WIFI_WAIT -> AVAIL_WAIT"));
    CHECK(!file_has(r->logp, TEST_PASS) && !file_has(r->logp, TEST_SSID) && !file_has(r->logp, TEST_SERIAL) && !file_has(r->logp, TEST_BT));
    mem_close(r);

    /* 2. accessory first: link_start=accessory sends our SYN at once; auto sends it after link_wait_ms */
    mem_open(r, "link_start", "accessory", 0);
    CHECK(ph_wait_up(&g_ph, 500) && file_has(r->logp, "SYN sent by us") && file_has(r->logp, "we sent the first SYN"));
    mem_close(r);
    mem_open(r, NULL, NULL, 0);
    CHECK(!ph_wait_up(&g_ph, 250) && !file_has(r->logp, "SYN sent by us"));
    CHECK(ph_wait_up(&g_ph, 300) && file_has(r->logp, "no SYN from the phone within 300 ms"));
    mem_close(r);
    mem_open(r, "link_start", "phone", 0); /* phone-only: we never send one; link sync times out */
    CHECK(!ph_wait_up(&g_ph, 2500) && wlcp_session_want_close(&r->s) == NULL);
    ph_run(&g_ph, 600, NULL, NULL);
    CHECK(g_ph.eof && file_has(r->logp, "timeout in phase LINK_SYNC after 3000 ms"));
    mem_close(r);

    /* 3. phase timeout in IDENT_WAIT (phone silent after the link is up) */
    mem_open(r, NULL, NULL, 1);
    CHECK(ph_wait_up(&g_ph, 500));
    ph_run(&g_ph, 3900, NULL, NULL);
    CHECK(!g_ph.eof);
    ph_run(&g_ph, 300, NULL, NULL);
    CHECK(g_ph.eof && file_has(r->logp, "timeout in phase IDENT_WAIT"));
    mem_close(r);

    /* 3b. WIFI_WAIT has its own long limit (first pairing: the phone asks only after the user accepted the car) */
    mem_open(r, "wifi_wait_timeout_ms", "6000", 1);
    CHECK(ph_wait_up(&g_ph, 1000) && ph_to_auth_ok(&g_ph, 500));
    CHECK(wlcp_session_phase(&r->s) == WP_WIFI_WAIT);
    ph_run(&g_ph, 4500, NULL, NULL); /* past phase_timeout_ms (4000) */
    CHECK(!g_ph.eof && wlcp_session_phase(&r->s) == WP_WIFI_WAIT);
    ph_run(&g_ph, 1800, NULL, NULL);
    CHECK(g_ph.eof && file_has(r->logp, "timeout in phase WIFI_WAIT"));
    mem_close(r);

    /* 3c. after 0x5703 no limit by default; a repeated 0x5702 (seen on every reconnect) is answered again */
    mem_open(r, NULL, NULL, 1);
    CHECK(mem_to_auth_done(r));
    CHECK(wlcp_session_phase(&r->s) == WP_AVAIL_WAIT && ph_count(&g_ph, 0x5703) == 1);
    ph_run(&g_ph, 12000, NULL, NULL);
    CHECK(!g_ph.eof && wlcp_session_want_close(&r->s) == NULL && !file_has(r->logp, "timeout in phase"));
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    ph_run(&g_ph, 300, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x5703) == 2 && !g_ph.eof);
    mem_close(r);

    /* 3d. keep_timeout_ms set: the link is closed after that long in AVAIL_WAIT */
    mem_open(r, "keep_timeout_ms", "2000", 1);
    CHECK(mem_to_auth_done(r));
    ph_run(&g_ph, 1700, NULL, NULL);
    CHECK(!g_ph.eof);
    ph_run(&g_ph, 600, NULL, NULL);
    CHECK(g_ph.eof && file_has(r->logp, "timeout in phase AVAIL_WAIT"));
    mem_close(r);

    /* 4. identification rejected: parameter ids logged, re-sent up to ident_retries, then closed */
    mem_open(r, "ident_retries", "2", 1);
    ph_wait_up(&g_ph, 500);
    ph_send_id(&g_ph, IAP2_ID_START_IDENTIFICATION);
    ph_wait(&g_ph, IAP2_ID_IDENTIFICATION_INFORMATION, 300);
    for (i = 1; i <= 3; i++) {
        uint8_t b[32];
        iap2_wr w;
        iap2_wr_init(&w, b, sizeof b);
        iap2_wr_msg_begin(&w, IAP2_ID_IDENTIFICATION_REJECTED);
        iap2_wr_param_none(&w, 17);
        iap2_wr_param_none(&w, 24);
        ph_send(&g_ph, b, iap2_wr_msg_end(&w));
        ph_wait_n(&g_ph, IAP2_ID_IDENTIFICATION_INFORMATION, i + 1, 300);
        if (i < 3)
            CHECK(ph_count(&g_ph, IAP2_ID_IDENTIFICATION_INFORMATION) == i + 1);
    }
    ph_run(&g_ph, 100, NULL, NULL);
    CHECK(ph_count(&g_ph, IAP2_ID_IDENTIFICATION_INFORMATION) == 3 && g_ph.eof);
    CHECK(file_has(r->logp, "IdentificationRejected: parameter ids rejected by the phone: 17(len 0) 24(len 0)"));
    CHECK(file_has(r->logp, "identification rejected too often"));
    mem_close(r);

    /* 5. AuthenticationFailed from the phone, and a signer failure (the settings app gets E_AUTH / E_MFI for its status) */
    g_mem_note = note_cb;
    g_note[0] = 0;
    mem_open(r, NULL, NULL, 1);
    ph_wait_up(&g_ph, 500);
    ph_send_id(&g_ph, IAP2_ID_AUTH_FAILED);
    ph_run(&g_ph, 100, NULL, NULL);
    CHECK(g_ph.eof && file_has(r->logp, "phone reports AuthenticationFailed"));
    CHECK(!strcmp(g_note, "E_AUTH"));
    mem_close(r);
    g_note[0] = 0;
    mem_open(r, NULL, NULL, 1);
    ph_wait_up(&g_ph, 500);
    g_signer_fail = 1;
    ph_send_id(&g_ph, IAP2_ID_REQUEST_AUTH_CERTIFICATE);
    ph_send_blob(&g_ph, IAP2_ID_REQUEST_AUTH_CHALLENGE_RESPONSE, 0, CHAL, 20);
    ph_run(&g_ph, 200, NULL, NULL);
    CHECK(g_ph.eof && ph_count(&g_ph, IAP2_ID_AUTH_RESPONSE) == 0 && file_has(r->logp, "authentication error"));
    CHECK(!strcmp(g_note, "E_MFI"));
    g_signer_fail = 0;
    mem_close(r);
    g_mem_note = NULL;

    /* 6. any order: authentication before identification, Wi-Fi request before both */
    mem_open(r, NULL, NULL, 1);
    ph_wait_up(&g_ph, 500);
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    ph_send_id(&g_ph, IAP2_ID_AUTH_SUCCEEDED);
    ph_run(&g_ph, 50, NULL, NULL);
    CHECK(ph_count(&g_ph, IAP2_ID_ACC_WIFI_CONFIG) == 1 && wlcp_session_phase(&r->s) == WP_IDENT_WAIT);
    ph_send_id(&g_ph, IAP2_ID_IDENTIFICATION_ACCEPTED);
    ph_run(&g_ph, 50, NULL, NULL);
    CHECK(wlcp_session_phase(&r->s) == WP_AVAIL_WAIT);
    mem_close(r);

    /* 7. StartSession gating: default off even with the gate file and an availability message */
    mem_open(r, NULL, NULL, 1);
    CHECK(mem_to_auth_done(r));
    r->gate = 1;
    memcpy(cert, "\0", 1);
    ph_send_id(&g_ph, 0x4300);
    ph_run(&g_ph, 600, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x4301) == 0 && wlcp_session_phase(&r->s) == WP_AVAIL_WAIT);
    CHECK(file_has(r->logp, "CarPlayAvailability received") && file_has(r->logp, "StartSession not sent"));
    mem_close(r);
    /* enabled in config but gate missing: waits and polls; gate appears: sent, parameters from the config, HANDOVER */
    mem_open(r, "send_start_session", "yes", 1);
    SETC(&r->c, "start_param", "0:str:pairing-test");
    SETC(&r->c, "start_param", "1:u8:7");
    CHECK(mem_to_auth_done(r));
    ph_send_id(&g_ph, 0x4300);
    ph_run(&g_ph, 700, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x4301) == 0 && wlcp_session_phase(&r->s) == WP_AVAIL_WAIT);
    r->gate = 1;
    CHECK(ph_wait(&g_ph, 0x4301, 400));
    {
        iap2_msg_view m;
        iap2_param p;
        int k = ph_last(&g_ph, 0x4301);
        CHECK(k >= 0 && iap2_msg_parse(g_ph.rmsg[k], g_ph.rlen[k], &m) == 0);
        CHECK(iap2_param_find(m.params, m.params_len, 0, &p) == 1 && p.len == 13 && !memcmp(p.data, "pairing-test", 13));
        CHECK(iap2_param_find(m.params, m.params_len, 1, &p) == 1 && p.len == 1 && p.data[0] == 7);
    }
    CHECK(wlcp_session_phase(&r->s) == WP_HANDOVER && file_has(r->logp, "phase AVAIL_WAIT -> START_SENT"));
    ph_send_id(&g_ph, 0x4300); /* a second availability does not start a second session */
    ph_run(&g_ph, 600, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x4301) == 1);
    mem_close(r);
    /* availability before the Wi-Fi reply: the start waits for the phase */
    mem_open(r, "send_start_session", "yes", 1);
    r->gate = 1;
    ph_wait_up(&g_ph, 500);
    ph_send_id(&g_ph, 0x4300);
    ph_run(&g_ph, 100, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x4301) == 0);
    CHECK(ph_happy(&g_ph, 500));
    CHECK(ph_wait(&g_ph, 0x4301, 400));
    mem_close(r);
    /* the settings app's policy (W3): a refused phone gets no 0x4301 and stays on Bluetooth (link open, AVAIL_WAIT); the hook gets
       the phone's address from 0x4E0E; allowed later on the same link (a changed setting): sent */
    g_mem_policy = pol_cb;
    g_pol_allow = 0;
    g_pol_calls = 0;
    g_pol_bt[0] = 0;
    mem_open(r, "send_start_session", "yes", 1);
    r->gate = 1;
    CHECK(mem_to_auth_done(r));
    {
        uint8_t addr[6] = {0xAA, 0xBB, 0xCC, 0x00, 0x11, 0x22};
        ph_send_blob(&g_ph, 0x4E0E, 0, addr, 6);
    }
    ph_send_id(&g_ph, 0x4300);
    ph_run(&g_ph, 700, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x4301) == 0 && wlcp_session_phase(&r->s) == WP_AVAIL_WAIT && !g_ph.eof && g_pol_calls >= 2 &&
          !strcmp(g_pol_bt, "AA:BB:CC:00:11:22"));
    CHECK(count_log(r->logp, "CarPlayStartSession held: this phone is not allowed by the setting Phones (not the default phone)") == 1);
    g_pol_allow = 1;
    CHECK(ph_wait(&g_ph, 0x4301, 400) && wlcp_session_phase(&r->s) == WP_HANDOVER &&
          file_has(r->logp, "the setting Phones allows this phone now"));
    mem_close(r);
    /* the policy does not know the phone's address (no 0x4E0E): held, then let through after WLCP_POLICY_UNKNOWN_MS (review I1:
       refusing is only for a phone known not to be the default one) */
    g_pol_allow = 2;
    g_pol_calls = 0;
    mem_open(r, "send_start_session", "yes", 1);
    r->gate = 1;
    CHECK(mem_to_auth_done(r));
    ph_send_id(&g_ph, 0x4300);
    ph_run(&g_ph, 2000, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x4301) == 0 && wlcp_session_phase(&r->s) == WP_AVAIL_WAIT && !g_ph.eof && g_pol_calls >= 2 && !g_pol_bt[0]);
    CHECK(count_log(r->logp, "CarPlayStartSession held: this phone is not allowed by the setting Phones (its Bluetooth address is not known yet)") == 1);
    CHECK(ph_wait(&g_ph, 0x4301, WLCP_POLICY_UNKNOWN_MS) && wlcp_session_phase(&r->s) == WP_HANDOVER &&
          count_log(r->logp, "the phone's Bluetooth address is still not known after 10000 ms: allowed") == 1 &&
          !file_has(r->logp, "the setting Phones allows this phone now"));
    mem_close(r);
    /* no hook (the daemon without the app) and a hook that allows: the same as before */
    g_pol_allow = 1;
    mem_open(r, "send_start_session", "yes", 1);
    r->gate = 1;
    CHECK(mem_to_auth_done(r));
    ph_send_id(&g_ph, 0x4300);
    CHECK(ph_wait(&g_ph, 0x4301, 400) && !file_has(r->logp, "held: this phone"));
    mem_close(r);
    g_mem_policy = NULL;
    /* handover_close_ms: the daemon closes the Bluetooth link itself */
    mem_open(r, "handover_close_ms", "800", 1);
    SETC(&r->c, "send_start_session", "yes");
    r->gate = 1;
    CHECK(mem_to_auth_done(r));
    ph_send_id(&g_ph, 0x4300);
    ph_run(&g_ph, 700, NULL, NULL);
    CHECK(!g_ph.eof);
    ph_run(&g_ph, 300, NULL, NULL);
    CHECK(g_ph.eof && file_has(r->logp, "handover: closing the Bluetooth link"));
    mem_close(r);

    /* 8. unknown messages: id, length and the first 32 bytes; phone updates only as far as documented (no values) */
    mem_open(r, NULL, NULL, 1);
    ph_wait_up(&g_ph, 500);
    for (i = 0; i < 40; i++)
        big[i] = (uint8_t)(0xA0 + i);
    ph_send_blob(&g_ph, 0x7777, 5, big, 40);
    ph_send_id(&g_ph, 0x7778);
    {
        uint8_t addr[6] = {0xDE, 0xAD, 0xBE, 0xEF, 0x12, 0x34};
        ph_send_blob(&g_ph, 0x4E0E, 1, addr, 6);
    }
    ph_run(&g_ph, 100, NULL, NULL);
    /* raw message: 40 40 00 32 77 77 | 00 2c 00 05 a0 a1 ... : 32 bytes shown = 6 header + 4 param header + 22 data bytes */
    CHECK(file_has(r->logp, "unhandled message 0x7777 len=50: 40 40 00 32 77 77 00 2c 00 05 a0 a1 a2"));
    CHECK(file_has(r->logp, "b5 ...") && !file_has(r->logp, "b6"));
    CHECK(file_has(r->logp, "unhandled message 0x7778 len=6: 40 40 00 06 77 78"));
    CHECK(file_has(r->logp, "phone update 0x4e0e DeviceTransportIdentifierNotification, params (id:len) 1:6"));
    CHECK(!file_has(r->logp, "de ad be ef") && !file_has(r->logp, "DE AD"));
    CHECK(r->s.n_unhandled == 2 && r->s.n_updates == 1 && !g_ph.eof);
    mem_close(r);

    /* 8a. detect mode (both references): detect bytes first, the phone's echo starts our SYN at once, no wait for link_wait_ms */
    mem_open(r, "link_detect", "yes", 0);
    CHECK(ph_wait_up(&g_ph, 250) && file_has(r->logp, "we sent the first SYN") && g_ph.l.st_detect >= 1);
    mem_close(r);

    /* 8b. options taken from the references: subscriptions after AA05, 0x5703 again after 0x4E0E (max 2), structured 0x4301 */
    mem_open(r, "send_subscriptions", "yes", 1);
    SETC(&r->c, "wifi_resend_on_transport_id", "yes");
    CHECK(mem_to_auth_done(r));
    CHECK(ph_count(&g_ph, 0x5000) == 1 && ph_count(&g_ph, 0x5200) == 1 && ph_count(&g_ph, 0xAE00) == 1 &&
          ph_count(&g_ph, 0x4157) == 1 && ph_count(&g_ph, 0x4154) == 1);
    {
        int before = ph_count(&g_ph, IAP2_ID_ACC_WIFI_CONFIG), k;
        uint8_t addr[6] = {1, 2, 3, 4, 5, 6};
        for (k = 0; k < 3; k++) {
            ph_send_blob(&g_ph, 0x4E0E, 0, addr, 6);
            ph_run(&g_ph, 60, NULL, NULL);
        }
        CHECK(ph_count(&g_ph, IAP2_ID_ACC_WIFI_CONFIG) == before + 2);
    }
    mem_close(r);
    mem_open(r, NULL, NULL, 1); /* defaults: none of that */
    CHECK(mem_to_auth_done(r));
    CHECK(ph_count(&g_ph, 0x5000) == 0);
    {
        int before = ph_count(&g_ph, IAP2_ID_ACC_WIFI_CONFIG);
        uint8_t addr[6] = {1, 2, 3, 4, 5, 6};
        ph_send_blob(&g_ph, 0x4E0E, 0, addr, 6);
        ph_run(&g_ph, 60, NULL, NULL);
        CHECK(ph_count(&g_ph, IAP2_ID_ACC_WIFI_CONFIG) == before);
    }
    mem_close(r);
    /* 8c. metadata trial: 0x5202 declared, the updates logged as structure only (no value, no byte dump), at most 5 per kind */
    mem_open(r, "send_subscriptions", "yes", 1);
    CHECK(mem_to_auth_done(r));
    {
        iap2_ident id;
        int k = ph_last(&g_ph, IAP2_ID_IDENTIFICATION_INFORMATION), j, has5202 = 0, has5000 = 0;
        CHECK(k >= 0 && !iap2_ident_parse(g_ph.rmsg[k], g_ph.rlen[k], &id));
        for (j = 0; j < (int)id.n_recv; j++)
            has5202 |= id.recv[j] == 0x5202;
        for (j = 0; j < (int)id.n_sent; j++)
            has5000 |= id.sent[j] == 0x5000;
        CHECK(has5202 && has5000);
    }
    {
        uint8_t b[200];
        iap2_wr w;
        int k;
        for (k = 0; k < 7; k++) {
            iap2_wr_init(&w, b, sizeof b);
            iap2_wr_msg_begin(&w, 0x5001);
            iap2_wr_group_begin(&w, 0);
            iap2_wr_param_str(&w, 1, "SeCrEtSongTitle");
            iap2_wr_param_u32(&w, 4, 123456);
            iap2_wr_group_end(&w);
            iap2_wr_group_begin(&w, 1);
            iap2_wr_param_u8(&w, 0, 1);
            iap2_wr_group_end(&w);
            ph_send(&g_ph, b, iap2_wr_msg_end(&w));
            ph_run(&g_ph, 30, NULL, NULL);
        }
        iap2_wr_init(&w, b, sizeof b);
        iap2_wr_msg_begin(&w, 0x4155);
        iap2_wr_param_str(&w, 0, "+48600SeCrEt");
        iap2_wr_param_str(&w, 2, "SeCrEtContact");
        ph_send(&g_ph, b, iap2_wr_msg_end(&w));
        iap2_wr_init(&w, b, sizeof b);
        iap2_wr_msg_begin(&w, 0x5202);
        iap2_wr_param_str(&w, 3, "SeCrEtStreet");
        ph_send(&g_ph, b, iap2_wr_msg_end(&w));
        ph_run(&g_ph, 100, NULL, NULL);
    }
    CHECK(file_has(r->logp, "metadata 0x5001 NowPlayingUpdate #1, ") && file_has(r->logp, "#5, ") &&
          !file_has(r->logp, "NowPlayingUpdate #6"));
    CHECK(file_has(r->logp, "params (id:len, values never logged) 0:28{ 1:16 4:4 } 1:5{ 0:1 }"));
    CHECK(file_has(r->logp, "metadata 0x4155 CallStateUpdate #1") && file_has(r->logp, "metadata 0x5202 RouteGuidanceManeuverUpdate #1"));
    CHECK(!file_has(r->logp, "SeCrEt") && !file_has(r->logp, "unhandled message 0x5001") && !file_has(r->logp, "unhandled message 0x4155") &&
          !g_ph.eof);
    mem_close(r);
    /* 8d. metadata trial: a rejected identification is sent once more without the subscription ids (no retry counted, no
     * subscription request afterwards), and the Wi-Fi handover goes on */
    mem_open(r, "send_subscriptions", "yes", 1);
    SETC(&r->c, "ident_retries", "0");
    ph_wait_up(&g_ph, 500);
    ph_send_id(&g_ph, IAP2_ID_START_IDENTIFICATION);
    ph_wait(&g_ph, IAP2_ID_IDENTIFICATION_INFORMATION, 300);
    {
        uint8_t b[32];
        iap2_wr w;
        iap2_ident id;
        int k, j, bad = 0;
        iap2_wr_init(&w, b, sizeof b);
        iap2_wr_msg_begin(&w, IAP2_ID_IDENTIFICATION_REJECTED);
        iap2_wr_param_none(&w, 6);
        ph_send(&g_ph, b, iap2_wr_msg_end(&w));
        CHECK(ph_wait_n(&g_ph, IAP2_ID_IDENTIFICATION_INFORMATION, 2, 300));
        k = ph_last(&g_ph, IAP2_ID_IDENTIFICATION_INFORMATION);
        CHECK(k >= 0 && !iap2_ident_parse(g_ph.rmsg[k], g_ph.rlen[k], &id));
        for (j = 0; j < (int)id.n_sent; j++)
            bad |= id.sent[j] == 0x5000 || id.sent[j] == 0x4154;
        for (j = 0; j < (int)id.n_recv; j++)
            bad |= id.recv[j] == 0x5001 || id.recv[j] == 0x5202 || id.recv[j] == 0x4155;
        CHECK(!bad && id.n_sent == 2 && file_has(r->logp, "metadata trial: identification rejected, sent again without the subscription message ids"));
    }
    ph_send_id(&g_ph, IAP2_ID_IDENTIFICATION_ACCEPTED);
    ph_run(&g_ph, 50, NULL, NULL);
    ph_send_id(&g_ph, IAP2_ID_REQUEST_AUTH_CERTIFICATE);
    CHECK(ph_wait(&g_ph, IAP2_ID_AUTH_CERTIFICATE, 300));
    ph_send_blob(&g_ph, IAP2_ID_REQUEST_AUTH_CHALLENGE_RESPONSE, 0, CHAL, 20);
    CHECK(ph_wait(&g_ph, IAP2_ID_AUTH_RESPONSE, 300));
    ph_send_id(&g_ph, IAP2_ID_AUTH_SUCCEEDED);
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    CHECK(ph_wait(&g_ph, IAP2_ID_ACC_WIFI_CONFIG, 300));
    CHECK(ph_count(&g_ph, 0x5000) == 0 && !g_ph.eof);
    mem_close(r);
    mem_open(r, "send_start_session", "yes", 1); /* structured 0x4301 from the start_* keys */
    r->gate = 1;
    CHECK(mem_to_auth_done(r));
    ph_send_blob(&g_ph, 0x4300, 1, (const uint8_t *)"\x01", 1); /* group with no valid layout is only logged */
    ph_run(&g_ph, 300, NULL, NULL);
    {
        iap2_carplay_start st;
        int k = ph_last(&g_ph, 0x4301);
        CHECK(k >= 0 && iap2_carplay_start_parse(g_ph.rmsg[k], g_ph.rlen[k], &st) == 0 && st.port == 7000 &&
              !strcmp(st.public_key, "test-public-key-0001") && st.n_ip == 1 && st.has_security && st.security == 2);
    }
    mem_close(r);

    /* 9. reopen starts clean */
    mem_open(r, NULL, NULL, 1);
    ph_wait_up(&g_ph, 500);
    ph_send_id(&g_ph, IAP2_ID_START_IDENTIFICATION);
    ph_send_id(&g_ph, IAP2_ID_IDENTIFICATION_ACCEPTED);
    ph_run(&g_ph, 100, NULL, NULL);
    CHECK(wlcp_session_phase(&r->s) == WP_AUTH_WAIT && r->s.ident_ok);
    wlcp_session_close(&r->s, "test: bridge closed");
    CHECK(wlcp_session_phase(&r->s) == WP_CLOSED);
    q_clear(&g_q_to_sess);
    q_clear(&g_q_to_phone);
    ph_free(&g_ph);
    ph_init(&g_ph, 100);
    g_ph.sess = &r->s;
    CHECK(wlcp_session_open(&r->s, 0x77, g_now) == 0);
    CHECK(wlcp_session_phase(&r->s) == WP_LINK_SYNC && !r->s.ident_ok && !r->s.auth_ok && !r->s.wifi_sent && r->s.ident_sent == 0);
    iap2_link_start(&g_ph.l, g_now);
    CHECK(ph_wait_up(&g_ph, 500) && ph_happy(&g_ph, 500));
    CHECK(wlcp_session_phase(&r->s) == WP_AVAIL_WAIT);
    mem_close(r);

    /* 12. wifi_source=uaputl: fresh values at every 0x5702, a failing source sends nothing and does not close the session */
    mem_open(r, "wifi_source", "uaputl", 1);
    SETC(&r->c, "uaputl_path", g_fk_tool);
    SETC(&r->c, "uaputl_timeout_ms", "300");
    SETC(&r->c, "wifi_chan_settle_ms", "0"); /* the channel gate has its own test (13) */
    fk_good();
    fk_out("sys_cfg_ssid", NULL); /* the source fails at first */
    CHECK(ph_wait_up(&g_ph, 500) && ph_to_auth_ok(&g_ph, 500));
    CHECK(wlcp_session_phase(&r->s) == WP_WIFI_WAIT);
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    ph_run(&g_ph, 300, NULL, NULL);
    CHECK(ph_count(&g_ph, IAP2_ID_ACC_WIFI_CONFIG) == 0 && wlcp_session_want_close(&r->s) == NULL && !g_ph.eof);
    CHECK(wlcp_session_phase(&r->s) == WP_WIFI_WAIT && !r->s.wifi_sent && !r->s.rt_have);
    CHECK(file_has(r->logp, "uaputl read failed"));
    fk_out("sys_cfg_ssid", "SSID = " RT_SSID "\n"); /* the phone asks again */
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    CHECK(ph_wait(&g_ph, IAP2_ID_ACC_WIFI_CONFIG, 500));
    {
        iap2_wifi_cfg w;
        int k = ph_last(&g_ph, IAP2_ID_ACC_WIFI_CONFIG);
        CHECK(k >= 0 && iap2_wifi_parse_reply(g_ph.rmsg[k], g_ph.rlen[k], &w) == 0 && !strcmp(w.ssid, RT_SSID) &&
              !strcmp(w.passphrase, RT_PASS) && w.security == IAP2_SEC_WPA2 && w.channel == 11);
    }
    CHECK(wlcp_session_phase(&r->s) == WP_AVAIL_WAIT && r->s.rt_have);
    /* a second request with a broken source: no stale reply, session still open */
    fk_out("sys_cfg_protocol", NULL);
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    ph_run(&g_ph, 300, NULL, NULL);
    CHECK(ph_count(&g_ph, IAP2_ID_ACC_WIFI_CONFIG) == 1 && wlcp_session_want_close(&r->s) == NULL && !g_ph.eof);
    /* changed values are picked up at the next request */
    fk_good();
    fk_out("sys_cfg_channel", "Mode    = Manual\nChannel = 6\n");
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    CHECK(ph_wait_n(&g_ph, IAP2_ID_ACC_WIFI_CONFIG, 2, 500));
    {
        iap2_wifi_cfg w;
        int k = ph_last(&g_ph, IAP2_ID_ACC_WIFI_CONFIG);
        CHECK(k >= 0 && iap2_wifi_parse_reply(g_ph.rmsg[k], g_ph.rlen[k], &w) == 0 && w.channel == 6);
    }
    CHECK(!file_has(r->logp, RT_PASS) && !file_has(r->logp, RT_SSID) && !file_has(r->logp, TEST_PASS));
    {
        char p[400];
        snprintf(p, sizeof p, "%s/FORBIDDEN", g_fk_dir);
        CHECK(access(p, F_OK) != 0);
    }
    mem_close(r);
    CHECK(r->s.rt_have == 0 && r->s.rt_wifi.ssid[0] == 0 && r->s.rt_wifi.passphrase[0] == 0); /* wiped at close */

    /* 13. channel gate: 0x5702 is answered only after the live channel was stable for wifi_chan_settle_ms; a later move is only
     * logged (the link is kept); an unstable channel is answered anyway after wifi_chan_max_wait_ms */
    mem_open(r, "wifi_source", "uaputl", 1);
    SETC(&r->c, "uaputl_path", g_fk_tool);
    SETC(&r->c, "uaputl_timeout_ms", "300");
    SETC(&r->c, "wifi_chan_settle_ms", "3000");
    SETC(&r->c, "wifi_chan_poll_ms", "500");
    SETC(&r->c, "wifi_chan_max_wait_ms", "8000");
    fk_good();
    CHECK(ph_wait_up(&g_ph, 500) && ph_to_auth_ok(&g_ph, 500));
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    ph_run(&g_ph, 800, NULL, NULL);
    CHECK(ph_count(&g_ph, IAP2_ID_ACC_WIFI_CONFIG) == 0 && file_has(r->logp, "wifi request held until the hotspot channel is stable"));
    ph_run(&g_ph, 3000, NULL, NULL);
    CHECK(ph_count(&g_ph, IAP2_ID_ACC_WIFI_CONFIG) == 1 && wlcp_session_phase(&r->s) == WP_AVAIL_WAIT);
    fk_out("sys_cfg_channel", "Mode    = Manual\nChannel = 9\n");
    ph_run(&g_ph, 1200, NULL, NULL);
    CHECK(file_has(r->logp, "hotspot channel moved from 11 to 9 after the Wi-Fi reply") && !g_ph.eof &&
          wlcp_session_want_close(&r->s) == NULL);
    mem_close(r);
    mem_open(r, "wifi_source", "uaputl", 1);
    SETC(&r->c, "uaputl_path", g_fk_tool);
    SETC(&r->c, "uaputl_timeout_ms", "300");
    SETC(&r->c, "wifi_chan_settle_ms", "3000");
    SETC(&r->c, "wifi_chan_poll_ms", "500");
    SETC(&r->c, "wifi_chan_max_wait_ms", "6000");
    fk_good();
    CHECK(ph_wait_up(&g_ph, 500) && ph_to_auth_ok(&g_ph, 500));
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    {
        int i2;
        for (i2 = 0; i2 < 10; i2++) { /* the channel flips every 600 ms: never stable */
            fk_out("sys_cfg_channel", (i2 & 1) ? "Channel = 11\n" : "Channel = 6\n");
            ph_run(&g_ph, 600, NULL, NULL);
        }
    }
    CHECK(ph_count(&g_ph, IAP2_ID_ACC_WIFI_CONFIG) == 1 && file_has(r->logp, "hotspot channel not stable after 6000 ms: answering anyway"));
    CHECK(!file_has(r->logp, RT_PASS) && !file_has(r->logp, RT_SSID));
    mem_close(r);

    /* 13b. link_start=auto, waiting for the phone's SYN: the channel watch's shorter wait counts, not the auto-start's longer one */
    mem_open(r, "wifi_source", "uaputl", 0);
    SETC(&r->c, "uaputl_path", g_fk_tool);
    SETC(&r->c, "uaputl_timeout_ms", "300");
    SETC(&r->c, "wifi_chan_settle_ms", "3000");
    SETC(&r->c, "wifi_chan_poll_ms", "500");
    fk_good();
    wl_deadline_set(&r->s.auto_start, g_now, 1000);
    CHECK(wlcp_session_poll(&r->s, g_now) == 500);
    CHECK(wlcp_session_poll(&r->s, g_now + 400) == 100);
    mem_close(r);

    /* 14. hotspot join watch: after the Wi-Fi reply the station count (uaputl sta_list) is polled; a rise above the count at the
     * reply is logged once; the reply line names whether uap0 has an IPv4 address (yes/no only); no MAC address of the fake
     * output ever reaches the log */
    mem_open(r, "wifi_source", "uaputl", 1);
    SETC(&r->c, "uaputl_path", g_fk_tool);
    SETC(&r->c, "uaputl_timeout_ms", "300");
    SETC(&r->c, "wifi_chan_settle_ms", "0");
    SETC(&r->c, "wifi_chan_poll_ms", "500");
    SETC(&r->c, "wifi_join_watch_ms", "5000");
    SETC(&r->c, "phone_gone_path", P("phone-gone"));
    fk_good();
    fk_out("sta_list", STA1); /* a station is already on the hotspot (another device) */
    CHECK(ph_wait_up(&g_ph, 500) && ph_to_auth_ok(&g_ph, 500));
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    CHECK(ph_wait(&g_ph, IAP2_ID_ACC_WIFI_CONFIG, 500));
    CHECK(file_has(r->logp, "channel 11, uap0 IPv4 address no") || file_has(r->logp, "channel 11, uap0 IPv4 address yes"));
    CHECK(file_has(r->logp, "hotspot stations at the Wi-Fi reply: 1"));
    ph_run(&g_ph, 1200, NULL, NULL);
    CHECK(!file_has(r->logp, "phone joined the hotspot") && r->s.join_on);
    fk_out("sta_list", STA2);
    ph_run(&g_ph, 700, NULL, NULL);
    CHECK(count_in(r->logp, "phone joined the hotspot (2 stations)") == 1 && !r->s.join_on);
    fk_out("sta_list", "Number of STA = 3\n");
    ph_run(&g_ph, 6000, NULL, NULL);
    CHECK(count_in(r->logp, "phone joined the hotspot") == 1 && !file_has(r->logp, "no new station on the hotspot"));
    CHECK(!file_has(r->logp, FK_MAC1) && !file_has(r->logp, FK_MAC2) && !file_has(r->logp, "02:5A") && !file_has(r->logp, "MAC Address") &&
          !file_has(r->logp, "Rssi"));
    CHECK(!file_has(r->logp, "02:5a") && !file_has(r->logp, "5a:00:00"));
    CHECK(!g_ph.eof && wlcp_session_want_close(&r->s) == NULL);
    /* B-R2: exactly one new station: its MAC is in the bt-phone file (0600), with the fixed handover time wifi_ts_ms */
    {
        char bt[40], id[130];
        unsigned long long ts, w1;
        struct stat sb;
        CHECK(read_btp(bt, id, &ts) && g_btp_have_wts && !strcmp(g_btp_mac, "02:5a:5a:00:00:02"));
        CHECK(file_has(r->logp, "pairing window bound to the new hotspot station"));
        CHECK(stat(P("bt-phone"), &sb) == 0 && (sb.st_mode & 0777) == 0600);
        w1 = g_btp_wts;
        ph_run(&g_ph, 5500, NULL, NULL); /* refresh: ts_ms moves on, wifi_ts_ms and the MAC stay */
        CHECK(read_btp(bt, id, &ts) && g_btp_have_wts && g_btp_wts == w1 && ts > w1 && !strcmp(g_btp_mac, "02:5a:5a:00:00:02"));
        ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG); /* the phone asks again: the handover time stays the first one */
        CHECK(ph_wait(&g_ph, IAP2_ID_ACC_WIFI_CONFIG, 500));
        ph_run(&g_ph, 100, NULL, NULL);
        CHECK(read_btp(bt, id, &ts) && g_btp_wts == w1);
    }
    /* phone-gone watch (poll 500 ms -> one run every 1000 ms, counted from the end of the run): on with the binding; the bound
       station listed or an unreadable list decides nothing; missing in phone_gone_misses (3) readable lists in a row writes phone-gone
       (no MAC in it or in the log); it runs without a Bluetooth link; the MAC seen again re-arms it; a new link ends it */
    {
        char *g;
        uint32_t t = g_now;
#define GONE_RUN(at) (t = (at), wlcp_gone_poll(&r->s, t) == -2 ? wlcp_gone_poll(&r->s, t) : 0)
        CHECK(file_has(r->logp, "phone-gone watch on") && r->s.gone_on);
        fk_out("sta_list", STA2);
        GONE_RUN(t + 1100);
        CHECK(r->s.gone_on && r->s.gone_miss == 0 && wlcp_gone_poll(&r->s, t + 500) > 0); /* not back to back */
        wlcp_session_close(&r->s, "test: the phone closed Bluetooth");
        fk_out("sta_list", "Number of STA = 1\n\nSTA 1 information:\nMAC Address: " FK_MAC1 "\n\n");
        GONE_RUN(t + 1100);
        GONE_RUN(t + 1100);
        CHECK(access(P("phone-gone"), F_OK) != 0 && r->s.gone_on && r->s.gone_miss == 2);
        fk_file("sta_list", "exit", "1");
        GONE_RUN(t + 1100);
        CHECK(access(P("phone-gone"), F_OK) != 0 && r->s.gone_miss == 2 && r->s.gone_errs == 1);
        CHECK(wlcp_gone_poll(&r->s, t + 1100) > 0); /* backoff: 2000 ms after an unreadable list */
        fk_file("sta_list", "exit", NULL);
        GONE_RUN(t + 2100);
        CHECK(access(P("phone-gone"), F_OK) == 0 && r->s.gone_on && r->s.gone_fired);
        g = slurp(P("phone-gone"));
        CHECK(g && !strncmp(g, "v=1\nts_ms=", 10) && strstr(g, "\nmac=02:5a:5a:00:00:02\n")); /* for airplayd's comparison */
        free(g);
        {
            struct stat gst;
            CHECK(stat(P("phone-gone"), &gst) == 0 && (gst.st_mode & 0777) == 0600);
        }
        CHECK(file_has(r->logp, "the bound station left the hotspot: phone-gone written") && !file_has(r->logp, "02:5a:5a:00:00:02"));
        unlink(P("phone-gone"));
        GONE_RUN(t + 1100);
        GONE_RUN(t + 1100);
        GONE_RUN(t + 1100);
        CHECK(access(P("phone-gone"), F_OK) != 0); /* fired once: no second notice while the phone stays away */
        fk_out("sta_list", STA2);
        GONE_RUN(t + 1100);
        CHECK(!r->s.gone_fired && file_has(r->logp, "the bound phone is back on the hotspot"));
        /* the notice cannot be written (a directory where the temporary file goes): not marked as sent, no note for the status
           file; the next list without the phone writes it, once */
        {
            char block[300];
            int k;
            snprintf(block, sizeof block, "%s.new", P("phone-gone"));
            fk_out("sta_list", "Number of STA = 1\n\nSTA 1 information:\nMAC Address: " FK_MAC1 "\n\n");
            CHECK(mkdir(block, 0755) == 0);
            g_gone_notes = 0;
            r->s.env.note = gone_note;
            for (k = 0; k < 3; k++)
                GONE_RUN(t + 1100);
            CHECK(access(P("phone-gone"), F_OK) != 0 && !r->s.gone_fired && r->s.gone_on && g_gone_notes == 0);
            CHECK(count_in(r->logp, "phone-gone file not written") == 1);
            CHECK(wlcp_gone_poll(&r->s, t + 500) > 0); /* no busy loop: the next list waits its turn */
            rmdir(block);
            GONE_RUN(t + 1100);
            CHECK(access(P("phone-gone"), F_OK) == 0 && r->s.gone_fired && g_gone_notes == 1);
            unlink(P("phone-gone"));
            for (k = 0; k < 4; k++)
                GONE_RUN(t + 1100);
            CHECK(access(P("phone-gone"), F_OK) != 0 && g_gone_notes == 1);
            /* three failed writes: given up (a late notice could end a new connection), until the phone is seen again */
            fk_out("sta_list", STA2);
            GONE_RUN(t + 1100);
            fk_out("sta_list", "Number of STA = 1\n\nSTA 1 information:\nMAC Address: " FK_MAC1 "\n\n");
            CHECK(mkdir(block, 0755) == 0);
            for (k = 0; k < 10; k++)
                GONE_RUN(t + 1100);
            CHECK(r->s.gone_write_errs == 3 && count_in(r->logp, "phone-gone given up") == 1);
            rmdir(block);
            for (k = 0; k < 4; k++)
                GONE_RUN(t + 1100);
            CHECK(access(P("phone-gone"), F_OK) != 0 && !r->s.gone_fired && g_gone_notes == 1);
            fk_out("sta_list", STA2);
            GONE_RUN(t + 1100);
            fk_out("sta_list", "Number of STA = 1\n\nSTA 1 information:\nMAC Address: " FK_MAC1 "\n\n");
            for (k = 0; k < 3; k++)
                GONE_RUN(t + 1100);
            CHECK(access(P("phone-gone"), F_OK) == 0 && r->s.gone_fired && g_gone_notes == 2);
            unlink(P("phone-gone"));
            fk_out("sta_list", STA2);
            GONE_RUN(t + 1100);
            r->s.env.note = NULL;
        }
        /* unreadable lists in a row end the watch */
        fk_file("sta_list", "exit", "1");
        for (unsigned k = 0; k < 8 && r->s.gone_on; k++)
            GONE_RUN(t + 40000);
        CHECK(!r->s.gone_on && file_has(r->logp, "phone-gone watch ended: the station list was not readable"));
        fk_file("sta_list", "exit", NULL);
        /* a new Bluetooth link ends a watch */
        r->s.gone_on = 1;
        CHECK(wlcp_session_open(&r->s, 0x0F, t) == 0 && !r->s.gone_on && file_has(r->logp, "phone-gone watch ended: a new Bluetooth link opened"));
#undef GONE_RUN
    }
    mem_close(r);
    /* two new stations at once: no binding (mac= absent), the window stays open for any client */
    mem_open(r, "wifi_source", "uaputl", 1);
    SETC(&r->c, "uaputl_path", g_fk_tool);
    SETC(&r->c, "uaputl_timeout_ms", "300");
    SETC(&r->c, "wifi_chan_settle_ms", "0");
    SETC(&r->c, "wifi_chan_poll_ms", "500");
    SETC(&r->c, "wifi_join_watch_ms", "5000");
    SETC(&r->c, "phone_gone_path", P("phone-gone"));
    fk_good();
    CHECK(ph_wait_up(&g_ph, 500) && ph_to_auth_ok(&g_ph, 500));
    {
        char bt[40], id[130];
        unsigned long long ts;
        CHECK(read_btp(bt, id, &ts) && !g_btp_have_wts && !g_btp_mac[0]); /* before the Wi-Fi reply: no window */
        ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
        CHECK(ph_wait(&g_ph, IAP2_ID_ACC_WIFI_CONFIG, 500));
        ph_run(&g_ph, 100, NULL, NULL);
        CHECK(read_btp(bt, id, &ts) && g_btp_have_wts && !g_btp_mac[0]);
        fk_out("sta_list", STA2);
        ph_run(&g_ph, 700, NULL, NULL);
        CHECK(file_has(r->logp, "phone joined the hotspot (2 stations)") && file_has(r->logp, "pairing window not bound to a hotspot MAC"));
        CHECK(read_btp(bt, id, &ts) && !g_btp_mac[0]);
        CHECK(!file_has(r->logp, "02:5A") && !file_has(r->logp, "02:5a"));
    }
    mem_close(r);
    /* no new station: one warning at the end of the watch, the link is kept */
    mem_open(r, "wifi_source", "uaputl", 1);
    SETC(&r->c, "uaputl_path", g_fk_tool);
    SETC(&r->c, "uaputl_timeout_ms", "300");
    SETC(&r->c, "wifi_chan_settle_ms", "0");
    SETC(&r->c, "wifi_chan_poll_ms", "500");
    SETC(&r->c, "wifi_join_watch_ms", "3000");
    fk_good();
    CHECK(ph_wait_up(&g_ph, 500) && ph_to_auth_ok(&g_ph, 500));
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    CHECK(ph_wait(&g_ph, IAP2_ID_ACC_WIFI_CONFIG, 500));
    ph_run(&g_ph, 2500, NULL, NULL);
    CHECK(!file_has(r->logp, "no new station on the hotspot"));
    ph_run(&g_ph, 1000, NULL, NULL);
    CHECK(count_in(r->logp, "W no new station on the hotspot within 3 s after the Wi-Fi reply: check that 'WLAN hotspot' is switched "
                            "on in the car's menu") == 1);
    ph_run(&g_ph, 3000, NULL, NULL);
    CHECK(count_in(r->logp, "no new station on the hotspot") == 1 && !g_ph.eof && wlcp_session_want_close(&r->s) == NULL);
    mem_close(r);
    /* the count cannot be read at the reply: the first count read is the reference; a link that ends first says so */
    mem_open(r, "wifi_source", "uaputl", 1);
    SETC(&r->c, "uaputl_path", g_fk_tool);
    SETC(&r->c, "uaputl_timeout_ms", "300");
    SETC(&r->c, "wifi_chan_settle_ms", "0");
    SETC(&r->c, "wifi_chan_poll_ms", "500");
    fk_good();
    fk_out("sta_list", NULL);
    CHECK(ph_wait_up(&g_ph, 500) && ph_to_auth_ok(&g_ph, 500));
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    CHECK(ph_wait(&g_ph, IAP2_ID_ACC_WIFI_CONFIG, 500));
    CHECK(file_has(r->logp, "hotspot station count not read at the Wi-Fi reply (sta_list: non-zero exit); watching up to 30000 ms"));
    fk_out("sta_list", STA1);
    ph_run(&g_ph, 700, NULL, NULL);
    CHECK(!file_has(r->logp, "phone joined the hotspot") && r->s.join_on && r->s.join_have_base && r->s.join_base == 1);
    mem_close(r);
    CHECK(file_has(r->logp, "hotspot join watch ended with the Bluetooth link") && !r->s.join_on);
    CHECK(!file_has(r->logp, FK_MAC1));
    /* wifi_join_watch_ms = 0: sta_list is never run (a hanging tool would show in the time), no join line */
    mem_open(r, "wifi_source", "uaputl", 1);
    SETC(&r->c, "uaputl_path", g_fk_tool);
    SETC(&r->c, "uaputl_timeout_ms", "300");
    SETC(&r->c, "wifi_chan_settle_ms", "0");
    SETC(&r->c, "wifi_join_watch_ms", "0");
    fk_good();
    fk_file("sta_list", "hang", "1");
    CHECK(ph_wait_up(&g_ph, 500) && ph_to_auth_ok(&g_ph, 500));
    {
        uint32_t t0 = real_ms();
        ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
        CHECK(ph_wait(&g_ph, IAP2_ID_ACC_WIFI_CONFIG, 500));
        ph_run(&g_ph, 2000, NULL, NULL);
        CHECK(real_ms() - t0 < 250);
    }
    CHECK(!file_has(r->logp, "hotspot station") && !file_has(r->logp, "phone joined") && !r->s.join_on);
    fk_file("sta_list", "hang", NULL);
    mem_close(r);
    /* wifi_source=config: no join watch, the reply line as before */
    mem_open(r, NULL, NULL, 1);
    CHECK(ph_wait_up(&g_ph, 500) && ph_happy(&g_ph, 500));
    CHECK(file_has(r->logp, "channel 11\n") && !file_has(r->logp, "IPv4 address") && !r->s.join_on);
    mem_close(r);
    /* channel watch on a broken uaputl: unreadable reads back off (not one run every wifi_chan_poll_ms) and end the watch after 8
     * in a row; the held reply still goes out after wifi_chan_max_wait_ms */
    mem_open(r, "wifi_source", "uaputl", 1);
    SETC(&r->c, "uaputl_path", g_fk_tool);
    SETC(&r->c, "uaputl_timeout_ms", "300");
    SETC(&r->c, "wifi_chan_settle_ms", "3000");
    SETC(&r->c, "wifi_chan_poll_ms", "500");
    SETC(&r->c, "wifi_chan_max_wait_ms", "6000");
    SETC(&r->c, "wifi_join_watch_ms", "0");
    fk_good();
    CHECK(ph_wait_up(&g_ph, 500) && ph_to_auth_ok(&g_ph, 500));
    fk_out("sys_cfg_channel", NULL); /* from now on the channel read fails (exit 9) */
    fk_calls_reset("sys_cfg_channel");
    r->s.chan_have = 0;
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    ph_run(&g_ph, 4000, NULL, NULL);
    CHECK(ph_count(&g_ph, IAP2_ID_ACC_WIFI_CONFIG) == 0 && fk_calls("sys_cfg_channel") <= 4); /* 0, +1 s, +2 s: not 8 runs */
    fk_out("sys_cfg_channel", "Mode    = Manual\nChannel = 11\n"); /* the reply itself reads the channel; then it fails again */
    ph_run(&g_ph, 2500, NULL, NULL);
    CHECK(ph_count(&g_ph, IAP2_ID_ACC_WIFI_CONFIG) == 1 || file_has(r->logp, "hotspot channel not stable after 6000 ms"));
    fk_out("sys_cfg_channel", NULL);
    ph_run(&g_ph, 70000, NULL, NULL);
    CHECK(file_has(r->logp, "hotspot channel watch ended: the channel was not readable 8 times in a row") && r->s.chan_off);
    {
        int before = fk_calls("sys_cfg_channel");
        ph_run(&g_ph, 10000, NULL, NULL);
        CHECK(fk_calls("sys_cfg_channel") == before && before <= 12); /* nothing more after the give-up */
    }
    CHECK(wlcp_session_want_close(&r->s) == NULL || ph_count(&g_ph, IAP2_ID_ACC_WIFI_CONFIG) == 1);
    mem_close(r);
    /* join watch on a broken sta_list: backoff and give-up instead of a run every wifi_chan_poll_ms for the whole window */
    mem_open(r, "wifi_source", "uaputl", 1);
    SETC(&r->c, "uaputl_path", g_fk_tool);
    SETC(&r->c, "uaputl_timeout_ms", "300");
    SETC(&r->c, "wifi_chan_settle_ms", "0");
    SETC(&r->c, "wifi_chan_poll_ms", "500");
    SETC(&r->c, "wifi_join_watch_ms", "300000");
    fk_good();
    fk_out("sta_list", NULL); /* every station read fails */
    fk_calls_reset("sta_list");
    CHECK(ph_wait_up(&g_ph, 500) && ph_to_auth_ok(&g_ph, 500));
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    CHECK(ph_wait(&g_ph, IAP2_ID_ACC_WIFI_CONFIG, 500) && r->s.join_on);
    ph_run(&g_ph, 8000, NULL, NULL);
    CHECK(r->s.join_on && fk_calls("sta_list") <= 5); /* 0 (reply), +0.5, +1, +2, +4 s: not 16 runs */
    ph_run(&g_ph, 80000, NULL, NULL);
    CHECK(!r->s.join_on && file_has(r->logp, "hotspot join watch ended: the station list was not readable 8 times in a row"));
    CHECK(fk_calls("sta_list") <= 9);
    mem_close(r);
    fk_good();
    g_fake_clock = 0;
}

/* ---------- 0x4301 and identification as observed in a working head-unit implementation ---------- */

#define OBS_PK "00112233445566778899aabbccddeeff00112233445566778899AABBCCDDEEFF"
static const char *g_lo_if; /* the host's loopback name with an IPv4 address (lo0 on macOS, lo on Linux) */

static void put_file(const char *path, const char *content)
{
    FILE *f;
    if (!content) {
        unlink(path);
        return;
    }
    f = fopen(path, "w");
    if (f) {
        fputs(content, f);
        fclose(f);
    }
}
static int count_log(const char *path, const char *needle)
{
    char *b = slurp(path), *q = b;
    int n = 0;
    while ((q = strstr(q, needle)) != NULL) {
        n++;
        q += strlen(needle);
    }
    free(b);
    return n;
}
/* the observed profile on the memory rig: uaputl source (fake tool) or config source, start_ip = auto on the loopback */
static void obs_open(mrig *r, int uaputl)
{
    mem_open(r, "send_start_session", "yes", 1);
    r->gate = 1;
    r->c.n_start_ip = 0;
    SETC(&r->c, "start_ip", "auto");
    SETC(&r->c, "start_ip_interface", g_lo_if);
    SETC(&r->c, "start_port", "5000");
    SETC(&r->c, "start_device_id", "02:00:00:00:00:A1");
    SETC(&r->c, "start_source_version", "320.17");
    SETC(&r->c, "start_public_key_file", P("pk.txt"));
    SETC(&r->c, "wifi_component_id", "1235");
    SETC(&r->c, "wifi_component_name", "@ssid");
    if (uaputl) {
        SETC(&r->c, "wifi_source", "uaputl");
        SETC(&r->c, "uaputl_path", g_fk_tool);
        SETC(&r->c, "uaputl_timeout_ms", "300");
        SETC(&r->c, "wifi_chan_settle_ms", "0");
        SETC(&r->c, "wifi_join_watch_ms", "0");
    }
}
static int obs_to_wifi(void)
{
    int ok = ph_wait_up(&g_ph, 500) && ph_to_auth_ok(&g_ph, 500);
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    return ok && ph_wait(&g_ph, IAP2_ID_ACC_WIFI_CONFIG, 600);
}
static int last_start(iap2_carplay_start *st)
{
    int k = ph_last(&g_ph, 0x4301);
    return k >= 0 && iap2_carplay_start_parse(g_ph.rmsg[k], g_ph.rlen[k], st) == 0;
}
static int no_secret(const char *logp)
{
    return !file_has(logp, RT_SSID) && !file_has(logp, RT_PASS) && !file_has(logp, TEST_SSID) && !file_has(logp, TEST_PASS) &&
           !file_has(logp, OBS_PK) && !file_has(logp, "00112233445566778899") && !file_has(logp, "127.0.0.1") &&
           !file_has(logp, "02:00:00:00:00:A1");
}

static void test_start_observed(void)
{
    mrig *r = &g_mr;
    iap2_carplay_start st;
    char dev[300], fsd[300], ppsd[300], p2[400];
    printf("0x4301 / identification, observed profile\n");
    g_lo_if = wlcp_if_has_ipv4("lo0") == 1 ? "lo0" : "lo";
    snprintf(dev, sizeof dev, "%s", P("wired-dev"));
    snprintf(fsd, sizeof fsd, "%s", P("wired-fs"));
    snprintf(ppsd, sizeof ppsd, "%s", P("wired-pps"));
    mkdir(dev, 0700);
    mkdir(fsd, 0700);
    mkdir(ppsd, 0700);

    /* configuration keys */
    {
        wlcp_conf d;
        char err[160];
        wlcp_conf_defaults(&d);
        CHECK(d.start_security_always == 1 && d.start_resend_on_chan == 1 && d.start_block_wired == 1 && d.start_wired_quiet_ms == 6000);
        CHECK(!strcmp(d.wired_ipod_dev, "/dev/ipod0") && !strcmp(d.wired_fs_dir, "/fs") && !strcmp(d.wired_pps_dir, "/ramdisk/pps/device"));
        CHECK(!strcmp(d.start_ip_if, "uap0") && !d.start_ip_auto && !d.wifi_comp_name_ssid && !strcmp(d.wifi_comp_name, "Wi-Fi"));
        CHECK(wlcp_conf_set(&d, "start_ip", "auto", err, sizeof err) == 0 && d.start_ip_auto && d.n_start_ip == 0);
        CHECK(wlcp_conf_set(&d, "start_ip", "10.0.0.1", err, sizeof err) != 0); /* no mix of auto and literal addresses */
        wlcp_conf_defaults(&d);
        CHECK(wlcp_conf_set(&d, "start_ip", "10.0.0.1", err, sizeof err) == 0 && wlcp_conf_set(&d, "start_ip", "auto", err, sizeof err) != 0);
        CHECK(wlcp_conf_set(&d, "start_ip_interface", "uap0;x", err, sizeof err) != 0);
        CHECK(wlcp_conf_set(&d, "start_public_key_file", "pk.txt", err, sizeof err) != 0);
        CHECK(wlcp_conf_set(&d, "start_public_key_file", "/mnt/persist/wcp/pk.txt", err, sizeof err) == 0);
        CHECK(wlcp_conf_set(&d, "start_block_wired", "maybe", err, sizeof err) != 0);
        CHECK(wlcp_conf_set(&d, "start_block_wired", "no", err, sizeof err) == 0 && d.start_block_wired == 0);
        CHECK(wlcp_conf_set(&d, "start_resend_on_channel_change", "no", err, sizeof err) == 0 && !d.start_resend_on_chan);
        CHECK(wlcp_conf_set(&d, "wired_pps_dir", "/a b", err, sizeof err) != 0);
        CHECK(wlcp_conf_set(&d, "wifi_component_name", "Fallback", err, sizeof err) == 0 &&
              wlcp_conf_set(&d, "wifi_component_name", "@ssid", err, sizeof err) == 0 && d.wifi_comp_name_ssid &&
              !strcmp(d.wifi_comp_name, "Fallback"));
        CHECK(wlcp_conf_set(&d, "wifi_component_id", "1235", err, sizeof err) == 0 && d.wifi_comp_id == 1235);
    }
    /* the key file reader: blanks and line ends removed, 64 hex digits */
    {
        char k[130], why[96];
        put_file(P("pk.txt"), "  " OBS_PK " \n");
        CHECK(wlcp_read_hex_key(P("pk.txt"), k, sizeof k, why, sizeof why) == 0 && !strcmp(k, OBS_PK));
        put_file(P("pk.txt"), "0011\n");
        CHECK(wlcp_read_hex_key(P("pk.txt"), k, sizeof k, why, sizeof why) == -1 && !k[0] && strstr(why, "64"));
        put_file(P("pk.txt"), "g0112233445566778899aabbccddeeff00112233445566778899aabbccddeeff\n");
        CHECK(wlcp_read_hex_key(P("pk.txt"), k, sizeof k, why, sizeof why) == -1 && !k[0] && strstr(why, "not hex"));
        put_file(P("pk.txt"), OBS_PK "00\n");
        CHECK(wlcp_read_hex_key(P("pk.txt"), k, sizeof k, why, sizeof why) == -1 && !k[0]);
        put_file(P("pk.txt"), NULL);
        CHECK(wlcp_read_hex_key(P("pk.txt"), k, sizeof k, why, sizeof why) == -1 && strstr(why, "cannot open"));
        wlcp_log_clear_secrets();
    }
    /* the interface address helper: the loopback has 127.0.0.1, a missing interface none */
    {
        char ip[48];
        CHECK(wlcp_if_ipv4(g_lo_if, ip, sizeof ip) == 1 && !strcmp(ip, "127.0.0.1"));
        CHECK(wlcp_if_ipv4("wlcpnone9", ip, sizeof ip) == 0 && !ip[0]);
    }

    /* 1. config source, observed layout: group 1 {0 SSID, 1 passphrase, 2 channel, 3 IPv4 (auto), 4 security 2}, 2 port, 3 AP MAC
     * text, 4 public key from the file, 5 source version; no parameter 0, no IPv6 */
    put_file(P("pk.txt"), OBS_PK "\n");
    obs_open(r, 0);
    CHECK(obs_to_wifi());
    {
        iap2_ident id;
        int k = ph_last(&g_ph, IAP2_ID_IDENTIFICATION_INFORMATION);
        CHECK(k >= 0 && iap2_ident_parse(g_ph.rmsg[k], g_ph.rlen[k], &id) == 0 && id.wifi.id == 1235 && !strcmp(id.wifi.name, TEST_SSID));
    }
    ph_send_id(&g_ph, 0x4300);
    CHECK(ph_wait(&g_ph, 0x4301, 400));
    CHECK(last_start(&st) && st.has_wireless && !strcmp(st.ssid, TEST_SSID) && !strcmp(st.passphrase, TEST_PASS) && st.channel == 11 &&
          st.n_ip == 1 && !strcmp(st.ip[0], "127.0.0.1") && st.has_security && st.security == 2 && st.port == 5000 &&
          !strcmp(st.device_id, "02:00:00:00:00:A1") && !strcmp(st.public_key, OBS_PK) && !strcmp(st.source_version, "320.17") &&
          !st.sdk_version[0] && !st.asset_id[0] && !st.has_mutual);
    {
        iap2_msg_view m;
        iap2_param p;
        int k = ph_last(&g_ph, 0x4301);
        CHECK(k >= 0 && iap2_msg_parse(g_ph.rmsg[k], g_ph.rlen[k], &m) == 0 && iap2_param_find(m.params, m.params_len, 0, &p) == 0);
    }
    CHECK(file_has(r->logp, "address " ) && file_has(r->logp, "127.0.0.x") && file_has(r->logp, "public key from file"));
    CHECK(no_secret(r->logp) && wlcp_session_phase(&r->s) == WP_HANDOVER);
    mem_close(r);

    /* 2. invalid and missing key file: parameter 4 left out with a warning; the message is still sent */
    put_file(P("pk.txt"), "abc\n");
    obs_open(r, 0);
    CHECK(obs_to_wifi());
    ph_send_id(&g_ph, 0x4300);
    CHECK(ph_wait(&g_ph, 0x4301, 400));
    CHECK(last_start(&st) && !st.public_key[0] && st.port == 5000 && !strcmp(st.source_version, "320.17"));
    {
        iap2_msg_view m;
        iap2_param p;
        int k = ph_last(&g_ph, 0x4301);
        CHECK(k >= 0 && iap2_msg_parse(g_ph.rmsg[k], g_ph.rlen[k], &m) == 0 && iap2_param_find(m.params, m.params_len, 4, &p) == 0);
    }
    CHECK(file_has(r->logp, "W CarPlayStartSession: public key file: not 64 hex digits, parameter 4 (public key) left out"));
    CHECK(!file_has(r->logp, "abc\n") && no_secret(r->logp));
    mem_close(r);
    put_file(P("pk.txt"), NULL);
    obs_open(r, 0);
    CHECK(obs_to_wifi());
    ph_send_id(&g_ph, 0x4300);
    CHECK(ph_wait(&g_ph, 0x4301, 400) && last_start(&st) && !st.public_key[0]);
    CHECK(file_has(r->logp, "public key file: cannot open, parameter 4 (public key) left out"));
    mem_close(r);

    /* 3. start_ip = auto on an interface without an address: nothing sent, one warning, retried; the link stays */
    put_file(P("pk.txt"), OBS_PK "\n");
    obs_open(r, 0);
    SETC(&r->c, "start_ip_interface", "wlcpnone9");
    CHECK(obs_to_wifi());
    ph_send_id(&g_ph, 0x4300);
    ph_run(&g_ph, 5000, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x4301) == 0 && count_log(r->logp, "W CarPlayStartSession not sent yet: wlcpnone9 has no IPv4 address") == 1);
    CHECK(!g_ph.eof && wlcp_session_want_close(&r->s) == NULL && wlcp_session_phase(&r->s) == WP_AVAIL_WAIT);
    SETC(&r->c, "start_ip_interface", g_lo_if); /* the address appears */
    ph_run(&g_ph, 2500, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x4301) == 1 && last_start(&st) && !strcmp(st.ip[0], "127.0.0.1"));
    mem_close(r);

    /* 4. wifi_source=uaputl: the wireless group is read fresh at send time (not the values of the 0x5703 before); @ssid names the
     * wireless component after the hotspot SSID read through uaputl */
    fk_good();
    obs_open(r, 1);
    CHECK(obs_to_wifi());
    {
        iap2_ident id;
        int k = ph_last(&g_ph, IAP2_ID_IDENTIFICATION_INFORMATION);
        CHECK(k >= 0 && iap2_ident_parse(g_ph.rmsg[k], g_ph.rlen[k], &id) == 0 && !strcmp(id.wifi.name, RT_SSID));
        CHECK(file_has(r->logp, "wireless component name: the hotspot SSID (masked)"));
    }
    fk_out("sys_cfg_ssid", "SSID = RtNet-Fresh-01\n");
    fk_out("sys_cfg_wpa_passphrase", "WPA passphrase = fresh-Pass-0099\n");
    fk_out("sys_cfg_channel", "Channel = 6\n");
    ph_send_id(&g_ph, 0x4300);
    CHECK(ph_wait(&g_ph, 0x4301, 1500));
    CHECK(last_start(&st) && !strcmp(st.ssid, "RtNet-Fresh-01") && !strcmp(st.passphrase, "fresh-Pass-0099") && st.channel == 6 &&
          st.has_security && st.security == 2 && !strcmp(st.ip[0], "127.0.0.1"));
    CHECK(no_secret(r->logp) && !file_has(r->logp, "RtNet-Fresh") && !file_has(r->logp, "fresh-Pass"));
    mem_close(r);
    /* the uaputl read fails at send time: nothing sent (no stale values), one warning, sent once the source works again */
    fk_good();
    obs_open(r, 1);
    CHECK(obs_to_wifi());
    fk_out("sys_cfg_protocol", NULL);
    ph_send_id(&g_ph, 0x4300);
    ph_run(&g_ph, 3000, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x4301) == 0 && count_log(r->logp, "CarPlayStartSession not sent yet: uaputl read failed") == 1 && !g_ph.eof);
    fk_good();
    CHECK(ph_wait(&g_ph, 0x4301, 3000) && last_start(&st) && !strcmp(st.ssid, RT_SSID));
    mem_close(r);
    /* @ssid fallback: the SSID cannot be read at identification time -> the configured name, with a warning */
    fk_good();
    fk_out("sys_cfg_ssid", NULL);
    obs_open(r, 1);
    SETC(&r->c, "wifi_component_name", "Fallback CP");
    CHECK(ph_wait_up(&g_ph, 500) && ph_to_auth_ok(&g_ph, 500));
    {
        iap2_ident id;
        int k = ph_last(&g_ph, IAP2_ID_IDENTIFICATION_INFORMATION);
        CHECK(k >= 0 && iap2_ident_parse(g_ph.rmsg[k], g_ph.rlen[k], &id) == 0 && !strcmp(id.wifi.name, "Fallback CP"));
        CHECK(file_has(r->logp, "W wireless component name: hotspot SSID not read (sys_cfg_ssid: non-zero exit), the configured name is used"));
    }
    mem_close(r);
    fk_good();

    /* 5. channel gate and resend: 0x4300 while the channel moves is held until it is stable; a move after 0x4301 sends it once
     * more (after the channel settled again), never a third time, and the Bluetooth link is kept */
    obs_open(r, 1);
    SETC(&r->c, "wifi_chan_settle_ms", "3000");
    SETC(&r->c, "wifi_chan_poll_ms", "500");
    SETC(&r->c, "wifi_chan_max_wait_ms", "8000");
    CHECK(ph_wait_up(&g_ph, 500) && ph_to_auth_ok(&g_ph, 500));
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    CHECK(ph_wait(&g_ph, IAP2_ID_ACC_WIFI_CONFIG, 4000));
    fk_out("sys_cfg_channel", "Channel = 9\n");
    ph_run(&g_ph, 600, NULL, NULL); /* the move is seen */
    ph_send_id(&g_ph, 0x4300);
    ph_run(&g_ph, 1000, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x4301) == 0 && file_has(r->logp, "CarPlayStartSession held until the hotspot channel is stable for 3000 ms"));
    CHECK(ph_wait(&g_ph, 0x4301, 3000) && last_start(&st) && st.channel == 9);
    ph_run(&g_ph, 1000, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x4301) == 1);
    fk_out("sys_cfg_channel", "Channel = 36\n");
    ph_run(&g_ph, 1500, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x4301) == 1 && file_has(r->logp, "hotspot channel moved after CarPlayStartSession"));
    CHECK(ph_wait_n(&g_ph, 0x4301, 2, 3000) && last_start(&st) && st.channel == 36);
    CHECK(file_has(r->logp, "CarPlayStartSession sent again with the new hotspot channel"));
    fk_out("sys_cfg_channel", "Channel = 1\n");
    ph_run(&g_ph, 6000, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x4301) == 2 && !g_ph.eof && wlcp_session_want_close(&r->s) == NULL && wlcp_session_phase(&r->s) == WP_HANDOVER);
    CHECK(no_secret(r->logp));
    mem_close(r);
    fk_good();
    /* 5b. visit 5 (phone still on the cable at 0x4301, then unplugged, never joined; 74 s in HANDOVER): no new hotspot station
     * start_join_retry_ms after 0x4301 -> sent again, at most start_join_retries times per link, the Bluetooth link kept */
    obs_open(r, 1);
    SETC(&r->c, "wifi_chan_settle_ms", "0");
    SETC(&r->c, "wifi_chan_poll_ms", "500");
    SETC(&r->c, "wifi_join_watch_ms", "30000");
    SETC(&r->c, "start_join_retry_ms", "2000");
    SETC(&r->c, "start_join_retries", "2");
    CHECK(ph_wait_up(&g_ph, 500) && ph_to_auth_ok(&g_ph, 500));
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    CHECK(ph_wait(&g_ph, IAP2_ID_ACC_WIFI_CONFIG, 2000));
    ph_send_id(&g_ph, 0x4300);
    CHECK(ph_wait(&g_ph, 0x4301, 2000));
    ph_run(&g_ph, 1500, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x4301) == 1);
    CHECK(ph_wait_n(&g_ph, 0x4301, 2, 2000) && file_has(r->logp, "no new hotspot station") &&
          file_has(r->logp, "CarPlayStartSession sent again (1 of 2): the phone had not joined the hotspot"));
    CHECK(ph_wait_n(&g_ph, 0x4301, 3, 3000) && file_has(r->logp, "CarPlayStartSession sent again (2 of 2)"));
    ph_run(&g_ph, 5000, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x4301) == 3 && !g_ph.eof && wlcp_session_want_close(&r->s) == NULL && wlcp_session_phase(&r->s) == WP_HANDOVER);
    CHECK(!file_has(r->logp, "sent again with the new hotspot channel") && no_secret(r->logp));
    mem_close(r);
    fk_good();
    /* the phone joins before start_join_retry_ms: no re-send */
    obs_open(r, 1);
    SETC(&r->c, "wifi_chan_settle_ms", "0");
    SETC(&r->c, "wifi_chan_poll_ms", "500");
    SETC(&r->c, "wifi_join_watch_ms", "30000");
    SETC(&r->c, "start_join_retry_ms", "2000");
    CHECK(ph_wait_up(&g_ph, 500) && ph_to_auth_ok(&g_ph, 500));
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    CHECK(ph_wait(&g_ph, IAP2_ID_ACC_WIFI_CONFIG, 2000));
    ph_send_id(&g_ph, 0x4300);
    CHECK(ph_wait(&g_ph, 0x4301, 2000));
    fk_out("sta_list", STA1);
    ph_run(&g_ph, 4000, NULL, NULL);
    CHECK(file_has(r->logp, "phone joined the hotspot") && ph_count(&g_ph, 0x4301) == 1 && !file_has(r->logp, "no new hotspot station"));
    mem_close(r);
    fk_good();

    /* 5c. car 2026-12-17 (3 of 4 boots): the phone, on the hotspot before the Bluetooth handshake, opens an AirPlay session after
     * 0x4301 and closes it without RECORD while the Bluetooth link waits in HANDOVER -> 0x4301 again start_resend_on_session_end_ms
     * after the end, counted with the join re-sends (start_join_retries), the Bluetooth link kept */
    g_mem_aps = aps_cb;
    aps_set(0, NULL);
    obs_open(r, 1);
    SETC(&r->c, "start_resend_on_session_end_ms", "1000");
    SETC(&r->c, "start_join_retries", "2");
    CHECK(obs_to_wifi());
    ph_send_id(&g_ph, 0x4300);
    CHECK(ph_wait(&g_ph, 0x4301, 2000) && wlcp_session_phase(&r->s) == WP_HANDOVER);
    aps_set(1, "ap761a-1");
    ph_run(&g_ph, 1500, NULL, NULL);
    aps_set(0, NULL);
    ph_run(&g_ph, 700, NULL, NULL); /* seen ended (poll 500 ms), the re-send waits 1000 ms */
    CHECK(ph_count(&g_ph, 0x4301) == 1 && file_has(r->logp, "AirPlay session ap761a-1 ended without RECORD while the Bluetooth link "
                                                              "waits in HANDOVER: CarPlayStartSession is sent again in 1000 ms"));
    CHECK(ph_wait_n(&g_ph, 0x4301, 2, 1500) &&
          file_has(r->logp, "CarPlayStartSession sent again (1 of 2): the AirPlay session had ended without RECORD") &&
          file_has(r->logp, "no new one came: CarPlayStartSession is sent once more (the Bluetooth link is kept)"));
    /* a second one: 2 of 2; a third: the limit is used up */
    aps_set(1, "ap761a-2");
    ph_run(&g_ph, 1000, NULL, NULL);
    aps_set(0, NULL);
    CHECK(ph_wait_n(&g_ph, 0x4301, 3, 2500) && file_has(r->logp, "CarPlayStartSession sent again (2 of 2)"));
    aps_set(1, "ap761a-3");
    ph_run(&g_ph, 1000, NULL, NULL);
    aps_set(0, NULL);
    ph_run(&g_ph, 3000, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x4301) == 3 && file_has(r->logp, "CarPlayStartSession not sent again, the 2 re-sends of this link"));
    CHECK(!g_ph.eof && wlcp_session_want_close(&r->s) == NULL && wlcp_session_phase(&r->s) == WP_HANDOVER);
    CHECK(!file_has(r->logp, "sent again with the new hotspot channel") && no_secret(r->logp));
    mem_close(r);
    /* the session reached RECORD (offered, then up) and ended: the normal path, no re-send */
    aps_set(0, NULL);
    obs_open(r, 1);
    SETC(&r->c, "start_resend_on_session_end_ms", "1000");
    CHECK(obs_to_wifi());
    ph_send_id(&g_ph, 0x4300);
    CHECK(ph_wait(&g_ph, 0x4301, 2000));
    aps_set(1, "ap1-1");
    ph_run(&g_ph, 1000, NULL, NULL);
    aps_set(2, "ap1-1");
    ph_run(&g_ph, 1000, NULL, NULL);
    aps_set(0, NULL);
    ph_run(&g_ph, 3000, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x4301) == 1 && !file_has(r->logp, "ended without RECORD") && file_has(r->logp, "ended after RECORD: no re-send"));
    mem_close(r);
    /* a session already up when it is first seen counts as RECORD too; an unreadable file in between changes nothing */
    aps_set(0, NULL);
    obs_open(r, 1);
    SETC(&r->c, "start_resend_on_session_end_ms", "1000");
    CHECK(obs_to_wifi());
    ph_send_id(&g_ph, 0x4300);
    CHECK(ph_wait(&g_ph, 0x4301, 2000));
    aps_set(2, "ap2-1");
    ph_run(&g_ph, 1000, NULL, NULL);
    aps_set(-1, NULL);
    ph_run(&g_ph, 2000, NULL, NULL);
    aps_set(0, NULL);
    ph_run(&g_ph, 3000, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x4301) == 1 && !file_has(r->logp, "ended without RECORD") &&
          file_has(r->logp, "AirPlay session file unreadable 3 times in a row"));
    mem_close(r);
    /* a new session before the delay is over: no re-send (the phone came back by itself) */
    aps_set(0, NULL);
    obs_open(r, 1);
    SETC(&r->c, "start_resend_on_session_end_ms", "2000");
    CHECK(obs_to_wifi());
    ph_send_id(&g_ph, 0x4300);
    CHECK(ph_wait(&g_ph, 0x4301, 2000));
    aps_set(1, "ap3-1");
    ph_run(&g_ph, 1000, NULL, NULL);
    aps_set(0, NULL);
    ph_run(&g_ph, 700, NULL, NULL);
    aps_set(1, "ap3-2");
    ph_run(&g_ph, 4000, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x4301) == 1 && file_has(r->logp, "AirPlay session ap3-1 ended without RECORD") &&
          file_has(r->logp, "a new AirPlay session came before the re-send: CarPlayStartSession is not sent again"));
    mem_close(r);
    /* the bridge connection closes before the delay is over: nothing is sent, the pending re-send is dropped */
    aps_set(0, NULL);
    obs_open(r, 1);
    SETC(&r->c, "start_resend_on_session_end_ms", "2000");
    CHECK(obs_to_wifi());
    ph_send_id(&g_ph, 0x4300);
    CHECK(ph_wait(&g_ph, 0x4301, 2000));
    aps_set(1, "ap4-1");
    ph_run(&g_ph, 1000, NULL, NULL);
    aps_set(0, NULL);
    ph_run(&g_ph, 700, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x4301) == 1);
    mem_close(r);
    CHECK(file_has(r->logp, "the re-send after the AirPlay session without RECORD is dropped: the Bluetooth link closed"));
    /* with the join rule: both count against start_join_retries together; the session re-send restarts the 20 s rule's clock */
    fk_good();
    aps_set(0, NULL);
    obs_open(r, 1);
    SETC(&r->c, "wifi_chan_poll_ms", "500");
    SETC(&r->c, "wifi_join_watch_ms", "30000");
    SETC(&r->c, "start_join_retry_ms", "3000");
    SETC(&r->c, "start_join_retries", "1");
    SETC(&r->c, "start_resend_on_session_end_ms", "500");
    CHECK(obs_to_wifi());
    ph_send_id(&g_ph, 0x4300);
    CHECK(ph_wait(&g_ph, 0x4301, 2000));
    aps_set(1, "ap5-1");
    ph_run(&g_ph, 600, NULL, NULL);
    aps_set(0, NULL);
    CHECK(ph_wait_n(&g_ph, 0x4301, 2, 1500) && file_has(r->logp, "CarPlayStartSession sent again (1 of 1): the AirPlay session"));
    ph_run(&g_ph, 6000, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x4301) == 2 && !file_has(r->logp, "no new hotspot station"));
    mem_close(r);
    fk_good();
    /* review of 2c72e71: the phone joined the hotspot before the Wi-Fi reply (no new station) and its AirPlay session is offered,
       then up: the no-new-station rule does not send 0x4301 again during that live session */
    aps_set(0, NULL);
    obs_open(r, 1);
    SETC(&r->c, "wifi_chan_poll_ms", "500");
    SETC(&r->c, "wifi_join_watch_ms", "30000");
    SETC(&r->c, "start_join_retry_ms", "3000");
    SETC(&r->c, "start_join_retries", "2");
    SETC(&r->c, "start_resend_on_session_end_ms", "500");
    CHECK(obs_to_wifi());
    ph_send_id(&g_ph, 0x4300);
    CHECK(ph_wait(&g_ph, 0x4301, 2000));
    aps_set(1, "ap8-1");
    ph_run(&g_ph, 3500, NULL, NULL); /* past start_join_retry_ms while offered */
    aps_set(2, "ap8-1");
    ph_run(&g_ph, 3000, NULL, NULL); /* and while up (RECORD) */
    CHECK(ph_count(&g_ph, 0x4301) == 1 && !file_has(r->logp, "no new hotspot station") && wlcp_session_phase(&r->s) == WP_HANDOVER);
    mem_close(r);
    fk_good();
    /* a session that reached RECORD and then ended, the link still in HANDOVER: the link counts as joined, so neither the
       no-new-station rule nor the session-end re-send sends 0x4301 again, even past start_join_retry_ms */
    aps_set(0, NULL);
    obs_open(r, 1);
    SETC(&r->c, "wifi_chan_poll_ms", "500");
    SETC(&r->c, "wifi_join_watch_ms", "30000");
    SETC(&r->c, "start_join_retry_ms", "3000");
    SETC(&r->c, "start_join_retries", "2");
    SETC(&r->c, "start_resend_on_session_end_ms", "500");
    CHECK(obs_to_wifi());
    ph_send_id(&g_ph, 0x4300);
    CHECK(ph_wait(&g_ph, 0x4301, 2000));
    aps_set(2, "ap8-2");
    ph_run(&g_ph, 1200, NULL, NULL); /* up (RECORD) */
    aps_set(0, NULL);
    ph_run(&g_ph, 4500, NULL, NULL); /* ended; past start_join_retry_ms after 0x4301 */
    CHECK(ph_count(&g_ph, 0x4301) == 1 && !file_has(r->logp, "no new hotspot station") &&
          !file_has(r->logp, "ended without RECORD") && wlcp_session_phase(&r->s) == WP_HANDOVER);
    mem_close(r);
    fk_good();
    /* the same without any session: the no-new-station rule sends it again after start_join_retry_ms (the fallback stays) */
    aps_set(0, NULL);
    obs_open(r, 1);
    SETC(&r->c, "wifi_chan_poll_ms", "500");
    SETC(&r->c, "wifi_join_watch_ms", "30000");
    SETC(&r->c, "start_join_retry_ms", "3000");
    SETC(&r->c, "start_join_retries", "2");
    SETC(&r->c, "start_resend_on_session_end_ms", "500");
    CHECK(obs_to_wifi());
    ph_send_id(&g_ph, 0x4300);
    CHECK(ph_wait(&g_ph, 0x4301, 2000));
    CHECK(ph_wait_n(&g_ph, 0x4301, 2, 5000) && file_has(r->logp, "no new hotspot station"));
    mem_close(r);
    fk_good();
    /* switch off (start_resend_on_session_end_ms = 0): the old behaviour, only the no-new-station rule */
    aps_set(0, NULL);
    obs_open(r, 1);
    SETC(&r->c, "start_resend_on_session_end_ms", "0");
    CHECK(obs_to_wifi());
    ph_send_id(&g_ph, 0x4300);
    CHECK(ph_wait(&g_ph, 0x4301, 2000));
    aps_set(1, "ap6-1");
    ph_run(&g_ph, 1000, NULL, NULL);
    aps_set(0, NULL);
    ph_run(&g_ph, 4000, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x4301) == 1 && !file_has(r->logp, "without RECORD"));
    mem_close(r);
    /* no watch at all without the hook (the daemon with airplay_session_path empty) */
    g_mem_aps = NULL;
    obs_open(r, 1);
    SETC(&r->c, "start_resend_on_session_end_ms", "500");
    CHECK(obs_to_wifi());
    ph_send_id(&g_ph, 0x4300);
    CHECK(ph_wait(&g_ph, 0x4301, 2000));
    aps_set(1, "ap7-1");
    ph_run(&g_ph, 1000, NULL, NULL);
    aps_set(0, NULL);
    ph_run(&g_ph, 3000, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x4301) == 1 && !file_has(r->logp, "without RECORD"));
    mem_close(r);
    /* the reader of airplayd's session file */
    {
        char id[WLCP_APS_ID];
        const char *f = P("aps-session");
        put_file(f, NULL);
        CHECK(wlcp_ap_session_read(f, id, sizeof id) == 0 && !id[0]);
        put_file(f, "v=1\nid=ap761a-1\nstate=offered\nname=Phone\nbt=AA:BB:CC:DD:EE:FF\nmodereq=prio\nroute=b\n");
        CHECK(wlcp_ap_session_read(f, id, sizeof id) == 1 && !strcmp(id, "ap761a-1"));
        put_file(f, "v=1\nid=ap761a-1\nstate=up\nname=Phone\nbt=\nmodereq=prio\n");
        CHECK(wlcp_ap_session_read(f, id, sizeof id) == 2 && !strcmp(id, "ap761a-1"));
        put_file(f, "v=1\nhotspot=want\n"); /* the hint-only file: no session */
        CHECK(wlcp_ap_session_read(f, id, sizeof id) == 0);
        put_file(f, "v=1\nid=x-1\nstate=weird\n");
        CHECK(wlcp_ap_session_read(f, id, sizeof id) == -1);
        put_file(f, "v=2\nid=x-1\nstate=up\n");
        CHECK(wlcp_ap_session_read(f, id, sizeof id) == -1);
        put_file(f, "v=1\nstate=up\n");
        CHECK(wlcp_ap_session_read(f, id, sizeof id) == -1);
        put_file(f, "v=1\nid=0123456789012345678901234567890123456789012\nstate=up\n");
        CHECK(wlcp_ap_session_read(f, id, sizeof id) == -1);
        put_file(f, NULL);
    }
    /* resend off: a move after 0x4301 is only logged */
    obs_open(r, 1);
    SETC(&r->c, "wifi_chan_settle_ms", "1000");
    SETC(&r->c, "wifi_chan_poll_ms", "500");
    SETC(&r->c, "start_resend_on_channel_change", "no");
    CHECK(ph_wait_up(&g_ph, 500) && ph_to_auth_ok(&g_ph, 500));
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    CHECK(ph_wait(&g_ph, IAP2_ID_ACC_WIFI_CONFIG, 2000));
    ph_send_id(&g_ph, 0x4300);
    CHECK(ph_wait(&g_ph, 0x4301, 2000));
    fk_out("sys_cfg_channel", "Channel = 9\n");
    ph_run(&g_ph, 4000, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x4301) == 1 && !file_has(r->logp, "hotspot channel moved after CarPlayStartSession") && !g_ph.eof);
    mem_close(r);
    fk_good();

    /* 6. wired guard: device node, /fs entry, PPS object with the Apple vendor id; held while present and for the quiet period
     * after it was last seen; an unrelated PPS object does not hold; start_block_wired = no ignores all of it */
    {
        static const char *const kinds[] = {"device node", "/fs entry", "PPS device object"};
        int kind;
        for (kind = 0; kind < 3; kind++) {
            char ev[400];
            if (kind == 0)
                snprintf(ev, sizeof ev, "%s/ipod0", dev);
            else if (kind == 1)
                snprintf(ev, sizeof ev, "%s/ipod-0", fsd);
            else
                snprintf(ev, sizeof ev, "%s/usb-dev7", ppsd);
            put_file(ev, kind == 2 ? "@usb-dev7\nproduct_id::0x12a8\nvendor_id::0x05ac\n" : "");
            obs_open(r, 0);
            snprintf(p2, sizeof p2, "%s/ipod0", dev);
            SETC(&r->c, "wired_ipod_dev", p2);
            SETC(&r->c, "wired_fs_dir", fsd);
            SETC(&r->c, "wired_pps_dir", ppsd);
            SETC(&r->c, "start_wired_quiet_ms", "2000");
            CHECK(obs_to_wifi());
            ph_send_id(&g_ph, 0x4300);
            ph_run(&g_ph, 1500, NULL, NULL);
            snprintf(p2, sizeof p2, "CarPlayStartSession held: a wired iPhone is present (%s)", kinds[kind]);
            CHECK(ph_count(&g_ph, 0x4301) == 0 && count_log(r->logp, p2) == 1);
            put_file(ev, NULL); /* unplugged: still held for the quiet period */
            ph_run(&g_ph, 1200, NULL, NULL);
            CHECK(ph_count(&g_ph, 0x4301) == 0 && file_has(r->logp, "CarPlayStartSession held: a wired iPhone was seen"));
            CHECK(ph_wait(&g_ph, 0x4301, 1500) && file_has(r->logp, "no wired iPhone for 2000 ms: CarPlayStartSession no longer held"));
            CHECK(!file_has(r->logp, "usb-dev7") && !file_has(r->logp, "ipod-0") && !file_has(r->logp, "0x05ac") && no_secret(r->logp));
            mem_close(r);
        }
        /* a PPS object of another vendor: absent, sent at once */
        snprintf(p2, sizeof p2, "%s/usb-dev8", ppsd);
        put_file(p2, "@usb-dev8\nvendor_id::0x0781\n");
        obs_open(r, 0);
        SETC(&r->c, "wired_ipod_dev", dev);
        SETC(&r->c, "wired_fs_dir", fsd);
        SETC(&r->c, "wired_pps_dir", ppsd);
        r->c.wired_ipod_dev[0] = 0;
        CHECK(obs_to_wifi());
        ph_send_id(&g_ph, 0x4300);
        CHECK(ph_wait(&g_ph, 0x4301, 300) && !file_has(r->logp, "wired iPhone"));
        mem_close(r);
        put_file(p2, NULL);
        /* start_block_wired = no */
        snprintf(p2, sizeof p2, "%s/ipod0", dev);
        put_file(p2, "");
        obs_open(r, 0);
        SETC(&r->c, "wired_ipod_dev", p2);
        SETC(&r->c, "start_block_wired", "no");
        CHECK(obs_to_wifi());
        ph_send_id(&g_ph, 0x4300);
        CHECK(ph_wait(&g_ph, 0x4301, 300) && !file_has(r->logp, "wired iPhone"));
        mem_close(r);
        put_file(p2, NULL);
    }
    put_file(P("pk.txt"), NULL);
    g_fake_clock = 0;
}

/* ---------- the daemon through the TCP bridge ---------- */

typedef enum { SG_FAKE = 0, SG_MFI_FAKE = 1 } sgkind;
static fdev g_child_fault; /* faults handed to the child (set before fork) */

static volatile sig_atomic_t g_cstop;
static void c_term(int s)
{
    (void)s;
    g_cstop = 1;
}

static pid_t spawn_daemon(wlcp_conf *conf, int kind)
{
    pid_t pid = fork();
    if (pid == 0) {
        static mfi_signer ms;
        iap2_signer sg = g_fake;
        int rc;
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = c_term;
        sigaction(SIGTERM, &sa, NULL);
        signal(SIGPIPE, SIG_IGN);
        if (kind == SG_MFI_FAKE) {
            mfi_dev dev;
            mfi_params mp;
            g_fd = g_child_fault;
            dev = fd_dev(&g_fd);
            mfi_default_params(&mp);
            mfi_signer_init(&ms, &dev, &mp);
            sg = mfi_signer_iface(&ms);
        }
        rc = wlcpd_run(conf, &sg, &g_cstop);
        _exit(rc);
    }
    return pid;
}
/* SIGTERM, wait up to 3 s; returns exit code, or -1 on a timeout (then SIGKILL) */
static int stop_daemon(pid_t pid)
{
    int st, i;
    kill(pid, SIGTERM);
    for (i = 0; i < 300; i++) {
        if (waitpid(pid, &st, WNOHANG) == pid)
            return WIFEXITED(st) ? WEXITSTATUS(st) : -2;
        msleep(10);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
    return -1;
}
static int wait_exit(pid_t pid, unsigned ms)
{
    int st;
    uint32_t end = real_ms() + ms;
    while ((int32_t)(end - real_ms()) > 0) {
        if (waitpid(pid, &st, WNOHANG) == pid)
            return WIFEXITED(st) ? WEXITSTATUS(st) : -2;
        msleep(10);
    }
    return -1;
}

typedef struct {
    wlcp_conf c;
    unsigned port;
    pid_t pid;
    char logp[300];
} drig;
static int d_start(drig *d, const char *k1, const char *v1, const char *k2, const char *v2, int kind)
{
    char err[100];
    memset(d, 0, sizeof *d);
    d->port = free_port();
    tconf(&d->c, d->port);
    if (k1)
        SETC(&d->c, k1, v1);
    if (k2)
        SETC(&d->c, k2, v2);
    wlcp_conf_validate(&d->c, err, sizeof err);
    snprintf(d->logp, sizeof d->logp, "%s", d->c.log_path);
    unlink(d->c.log_path);
    unlink(d->c.pid_path);
    unlink(d->c.gate_file);
    d->pid = spawn_daemon(&d->c, kind);
    return wait_log(d->logp, "listening on bridge port", 3000) ? 0 : -1;
}
static void d_phone(drig *d, phone *p, int phone_starts)
{
    ph_init(p, 100);
    CHECK(ph_connect(p, d->port) == 0);
    if (phone_starts)
        iap2_link_start(&p->l, real_ms());
}

static void test_tcp(void)
{
    drig d;
    phone *p = &g_ph;
    char *lg;
    int i;
    printf("daemon over TCP\n");

    /* 1. happy path to the Wi-Fi reply, phone first; secrets masked at debug level; clean SIGTERM */
    CHECK(d_start(&d, NULL, NULL, NULL, NULL, SG_FAKE) == 0);
    CHECK(file_size(d.c.pid_path) > 0 && file_has(d.c.pid_path, "\n"));
    d_phone(&d, p, 1);
    CHECK(ph_wait_up(p, 1000));
    CHECK(ph_happy(p, 1500));
    CHECK(check_ident_msg(p, &d.c) && check_auth_msgs(p) && check_wifi_msg(p, &d.c));
    CHECK(wait_log(d.logp, "phase WIFI_WAIT -> AVAIL_WAIT", 500));
    { /* heartbeat: a counter line from the main loop, rewritten every 2 s (.new + rename: never a partial file) */
        char hb1[32] = "", hb2[32] = "";
        unsigned long v1 = 0, v2 = 0;
        uint32_t end = real_ms() + 3500;
        FILE *f = fopen(d.c.heartbeat_path, "r");
        CHECK(f && fgets(hb1, sizeof hb1, f) && strchr(hb1, '\n') && (v1 = strtoul(hb1, NULL, 10)) >= 1);
        if (f)
            fclose(f);
        do {
            msleep(100);
            f = fopen(d.c.heartbeat_path, "r");
            hb2[0] = 0;
            if (f) {
                if (!fgets(hb2, sizeof hb2, f))
                    hb2[0] = 0;
                fclose(f);
            }
            v2 = strtoul(hb2, NULL, 10);
        } while (v2 <= v1 && (int32_t)(end - real_ms()) > 0);
        CHECK(v2 == v1 + 1 && strchr(hb2, '\n'));
    }
    ph_free(p);
    CHECK(wait_log(d.logp, "bridge connection closed", 1000));
    CHECK(stop_daemon(d.pid) == 0);
    CHECK(file_size(d.c.pid_path) < 0); /* pid file removed on clean shutdown */
    CHECK(file_size(d.c.heartbeat_path) < 0); /* heartbeat removed at exit */
    lg = slurp(d.logp);
    CHECK(!strstr(lg, TEST_PASS) && !strstr(lg, TEST_SSID) && !strstr(lg, TEST_SERIAL) && !strstr(lg, TEST_BT));
    CHECK(!strstr(lg, "aa:bb:cc:00:11:22") && !strstr(lg, "Test Unit") && !strstr(lg, "TEST-MODEL-9"));
    CHECK(strstr(lg, "wifi configuration sent (ssid and passphrase masked)") && strstr(lg, "wlcpd stopping (signal)"));
    CHECK(strstr(lg, "passphrase set") && strstr(lg, "start_session off"));
    free(lg);

    /* 2. accessory first (our SYN at once) and auto (after link_wait_ms) */
    CHECK(d_start(&d, "link_start", "accessory", NULL, NULL, SG_FAKE) == 0);
    d_phone(&d, p, 0);
    CHECK(ph_wait_up(p, 1500) && ph_happy(p, 1500) && check_wifi_msg(p, &d.c));
    ph_free(p);
    CHECK(stop_daemon(d.pid) == 0 && file_has(d.logp, "link up: we sent the first SYN"));
    CHECK(d_start(&d, NULL, NULL, NULL, NULL, SG_FAKE) == 0);
    d_phone(&d, p, 0);
    CHECK(ph_wait_up(p, 1500) && ph_happy(p, 1500));
    ph_free(p);
    CHECK(stop_daemon(d.pid) == 0 && file_has(d.logp, "no SYN from the phone within 300 ms"));

    /* 3. lost packets both ways: retransmission through the bridge */
    CHECK(d_start(&d, NULL, NULL, NULL, NULL, SG_FAKE) == 0);
    d_phone(&d, p, 1);
    CHECK(ph_wait_up(p, 1000));
    p->drop_tx = 1; /* the next packet to the daemon is lost: the phone retransmits */
    p->drop_rx = 1; /* and the daemon's next packet is lost: the daemon retransmits */
    CHECK(ph_happy(p, 2500));
    CHECK(check_ident_msg(p, &d.c) && check_auth_msgs(p) && check_wifi_msg(p, &d.c));
    CHECK(p->l.st_retrans > 0 || p->l.st_dup > 0 || p->l.st_ooo > 0);
    CHECK(p->drop_tx == 0 && p->drop_rx == 0);
    ph_free(p);
    CHECK(stop_daemon(d.pid) == 0);

    /* 4. MFi signer on the register-level fake, with retry paths (lock busy, NACKs, one chip error) */
    fd_reset(&g_child_fault);
    g_child_fault.lock_busy = 2;
    g_child_fault.wr_nack_20 = 2;
    g_child_fault.rd_nack_status = 3;
    g_child_fault.err_sign = 1;
    g_child_fault.rd_nack_cert = 2;
    CHECK(d_start(&d, NULL, NULL, NULL, NULL, SG_MFI_FAKE) == 0);
    d_phone(&d, p, 1);
    CHECK(ph_wait_up(p, 1000));
    CHECK(ph_happy(p, 4000));
    {
        iap2_msg_view m;
        iap2_param pr;
        uint8_t ref[128];
        int ic = ph_last(p, IAP2_ID_AUTH_CERTIFICATE), is = ph_last(p, IAP2_ID_AUTH_RESPONSE);
        size_t k;
        CHECK(ic >= 0 && is >= 0);
        if (ic >= 0 && is >= 0) {
            CHECK(!iap2_msg_parse(p->rmsg[ic], p->rlen[ic], &m) && iap2_param_find(m.params, m.params_len, 0, &pr) == 1 && pr.len == 908);
            for (k = 0; k < pr.len; k++)
                if (pr.data[k] != fd_cert_byte(k))
                    break;
            CHECK(k == pr.len);
            CHECK(!iap2_msg_parse(p->rmsg[is], p->rlen[is], &m) && iap2_param_find(m.params, m.params_len, 0, &pr) == 1 && pr.len == 128);
            fd_sig_ref(CHAL, ref);
            CHECK(!memcmp(pr.data, ref, 128));
        }
    }
    CHECK(file_has(d.logp, "mfi: signature failed") || file_has(d.logp, "chip reports error"));
    CHECK(file_has(d.logp, "retry 1 of"));
    ph_free(p);
    CHECK(stop_daemon(d.pid) == 0);
    /* a chip that always reports an error: no AuthenticationResponse, the link is closed, the daemon keeps serving */
    fd_reset(&g_child_fault);
    g_child_fault.err_forever = 1;
    CHECK(d_start(&d, NULL, NULL, NULL, NULL, SG_MFI_FAKE) == 0);
    d_phone(&d, p, 1);
    ph_wait_up(p, 1000);
    ph_send_id(p, IAP2_ID_REQUEST_AUTH_CERTIFICATE);
    ph_wait(p, IAP2_ID_AUTH_CERTIFICATE, 1500);
    ph_send_blob(p, IAP2_ID_REQUEST_AUTH_CHALLENGE_RESPONSE, 0, CHAL, 20);
    CHECK(ph_wait_eof(p, 3000) && ph_count(p, IAP2_ID_AUTH_RESPONSE) == 0);
    CHECK(file_has(d.logp, "mfi: signature gave up") && file_has(d.logp, "closing the link: authentication error"));
    ph_free(p);
    d_phone(&d, p, 1); /* still alive */
    CHECK(ph_wait_up(p, 1000));
    ph_free(p);
    CHECK(stop_daemon(d.pid) == 0);

    /* 5. identification rejected too often: link closed, ids logged */
    CHECK(d_start(&d, "ident_retries", "1", NULL, NULL, SG_FAKE) == 0);
    d_phone(&d, p, 1);
    ph_wait_up(p, 1000);
    ph_send_id(p, IAP2_ID_START_IDENTIFICATION);
    ph_wait(p, IAP2_ID_IDENTIFICATION_INFORMATION, 1000);
    for (i = 0; i < 2; i++) {
        uint8_t b[32];
        iap2_wr w;
        iap2_wr_init(&w, b, sizeof b);
        iap2_wr_msg_begin(&w, IAP2_ID_IDENTIFICATION_REJECTED);
        iap2_wr_param_none(&w, 24);
        ph_send(p, b, iap2_wr_msg_end(&w));
        ph_run(p, 100, NULL, NULL);
    }
    CHECK(ph_wait_eof(p, 1500) && ph_count(p, IAP2_ID_IDENTIFICATION_INFORMATION) == 2);
    CHECK(file_has(d.logp, "parameter ids rejected by the phone: 24(len 0)") && file_has(d.logp, "identification rejected too often"));
    ph_free(p);
    CHECK(stop_daemon(d.pid) == 0);

    /* 6. unknown messages are logged with id, length and the first 32 bytes */
    CHECK(d_start(&d, NULL, NULL, NULL, NULL, SG_FAKE) == 0);
    d_phone(&d, p, 1);
    ph_wait_up(p, 1000);
    {
        uint8_t big[40];
        for (i = 0; i < 40; i++)
            big[i] = (uint8_t)(0x10 + i);
        ph_send_blob(p, 0x6001, 9, big, 40);
    }
    ph_send_id(p, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    CHECK(ph_wait(p, IAP2_ID_ACC_WIFI_CONFIG, 1000)); /* ordering: the unknown message was processed before */
    CHECK(file_has(d.logp, "unhandled message 0x6001 len=50: 40 40 00 32 60 01 00 2c 00 09 10 11") && file_has(d.logp, "..."));
    ph_free(p);
    CHECK(stop_daemon(d.pid) == 0);

    /* 7. StartSession gating over the bridge: off by default (gate present), on only with config and gate */
    CHECK(d_start(&d, NULL, NULL, NULL, NULL, SG_FAKE) == 0);
    { FILE *f = fopen(d.c.gate_file, "w"); if (f) fclose(f); }
    d_phone(&d, p, 1);
    ph_wait_up(p, 1000);
    CHECK(ph_happy(p, 1500));
    ph_send_id(p, 0x4300);
    ph_run(p, 700, NULL, NULL);
    CHECK(ph_count(p, 0x4301) == 0 && file_has(d.logp, "StartSession not sent (send_start_session is off)"));
    ph_free(p);
    CHECK(stop_daemon(d.pid) == 0);
    CHECK(d_start(&d, "send_start_session", "yes", "start_param", "0:str:x1", SG_FAKE) == 0);
    d_phone(&d, p, 1);
    ph_wait_up(p, 1000);
    CHECK(ph_happy(p, 1500));
    ph_send_id(p, 0x4300);
    ph_run(p, 700, NULL, NULL);
    CHECK(ph_count(p, 0x4301) == 0 && !file_has(d.logp, "StartSession not sent"));
    { FILE *f = fopen(d.c.gate_file, "w"); if (f) fclose(f); }
    CHECK(ph_wait(p, 0x4301, 1000));
    CHECK(file_has(d.logp, "phase AVAIL_WAIT -> START_SENT"));
    ph_free(p);
    CHECK(stop_daemon(d.pid) == 0);

    /* 8. bridge disconnect mid-phase, then reconnect starts clean; a new connection replaces a stale one */
    CHECK(d_start(&d, NULL, NULL, NULL, NULL, SG_FAKE) == 0);
    d_phone(&d, p, 1);
    ph_wait_up(p, 1000);
    ph_send_id(p, IAP2_ID_START_IDENTIFICATION);
    ph_send_id(p, IAP2_ID_IDENTIFICATION_ACCEPTED);
    CHECK(ph_wait(p, IAP2_ID_IDENTIFICATION_INFORMATION, 1000));
    ph_run(p, 100, NULL, NULL);
    ph_free(p); /* close in the middle of the authentication phase */
    CHECK(wait_log(d.logp, "phase AUTH_WAIT -> CLOSED", 1000));
    d_phone(&d, p, 1);
    CHECK(ph_wait_up(p, 1000));
    CHECK(ph_happy(p, 1500) && check_wifi_msg(p, &d.c));
    CHECK(ph_count(p, IAP2_ID_IDENTIFICATION_INFORMATION) == 1); /* nothing left over from the first link */
    {
        phone q;
        d_phone(&d, &q, 1); /* second connection while the first is open */
        CHECK(ph_wait_up(&q, 1000));
        CHECK(ph_wait_eof(p, 1500));
        CHECK(wait_log(d.logp, "replaced by a new connection", 500));
        CHECK(ph_happy(&q, 1500));
        ph_free(&q);
    }
    ph_free(p);
    CHECK(wait_log(d.logp, "bridge connection #3 accepted", 500));
    CHECK(stop_daemon(d.pid) == 0);

    /* 9. log cap through the daemon: 4 KB cap, flood of unknown messages, daemon still answers afterwards */
    CHECK(d_start(&d, "log_cap_kb", "4", NULL, NULL, SG_FAKE) == 0);
    d_phone(&d, p, 1);
    ph_wait_up(p, 1000);
    {
        uint8_t big[40] = {0};
        for (i = 0; i < 80; i++)
            while (ph_send_blob(p, (uint16_t)(0x6002 + i), 1, big, 40) < 0) /* different ids: different lines (repeats are summarised) */
                ph_run(p, 5, NULL, NULL); /* send window full: wait for acks */
    }
    while (ph_send_id(p, IAP2_ID_REQUEST_ACC_WIFI_CONFIG) < 0)
        ph_run(p, 5, NULL, NULL);
    CHECK(ph_wait(p, IAP2_ID_ACC_WIFI_CONFIG, 2000));
    {
        char l1[600];
        snprintf(l1, sizeof l1, "%s.1", d.logp);
        CHECK(file_size(d.logp) <= 4096 && file_size(l1) > 0 && file_size(l1) <= 4096 && file_has(d.logp, "log rotation"));
    }
    ph_free(p);
    CHECK(stop_daemon(d.pid) == 0);
    CHECK(file_size(d.logp) <= 4096);

    /* 10. second instance refused; stale pid file replaced; listen failure; unusable log */
    CHECK(d_start(&d, NULL, NULL, NULL, NULL, SG_FAKE) == 0);
    {
        wlcp_conf c2;
        pid_t p2;
        char *pid1 = slurp(d.c.pid_path), *pid2;
        tconf(&c2, free_port());
        SETC(&c2, "pid_path", d.c.pid_path); /* same pid file, own log and port */
        SETC(&c2, "log_path", P("second.log"));
        p2 = spawn_daemon(&c2, SG_FAKE);
        CHECK(wait_exit(p2, 3000) == WLCPD_E_RUNNING);
        pid2 = slurp(d.c.pid_path);
        CHECK(!strcmp(pid1, pid2) && atol(pid1) == (long)d.pid);
        CHECK(file_has(P("second.log"), "another wlcpd instance is running"));
        free(pid1);
        free(pid2);
    }
    d_phone(&d, p, 1); /* the first one still works */
    CHECK(ph_wait_up(p, 1000) && ph_happy(p, 1500));
    ph_free(p);
    CHECK(stop_daemon(d.pid) == 0);
    {
        /* stale pid file of a dead process */
        pid_t dead = fork();
        FILE *f;
        if (dead == 0)
            _exit(0);
        waitpid(dead, NULL, 0);
        f = fopen(P("wlcpd.pid"), "w");
        fprintf(f, "%ld\n", (long)dead);
        fclose(f);
        d.port = free_port();
        tconf(&d.c, d.port);
        unlink(d.c.log_path);
        d.pid = spawn_daemon(&d.c, SG_FAKE);
        CHECK(wait_log(d.logp, "listening on bridge port", 3000));
        { char *s = slurp(d.c.pid_path); CHECK(atol(s) == (long)d.pid); free(s); }
        {
            /* the port is taken: a daemon with another pid file refuses with a listen error and releases its pid file */
            wlcp_conf c3;
            pid_t p3;
            tconf(&c3, d.port);
            SETC(&c3, "pid_path", P("third.pid"));
            SETC(&c3, "log_path", P("third.log"));
            p3 = spawn_daemon(&c3, SG_FAKE);
            CHECK(wait_exit(p3, 3000) == WLCPD_E_LISTEN && file_size(P("third.pid")) < 0);
            CHECK(file_has(P("third.log"), "cannot listen on the bridge port"));
        }
        CHECK(stop_daemon(d.pid) == 0);
    }
    {
        wlcp_conf c4;
        pid_t p4;
        tconf(&c4, free_port());
        SETC(&c4, "log_path", P("nodir/deeper/x.log"));
        p4 = spawn_daemon(&c4, SG_FAKE);
        CHECK(wait_exit(p4, 3000) == WLCPD_E_LOG && file_size(c4.pid_path) < 0);
    }

    /* 11. SIGTERM while a link is open: clean exit, pid file gone */
    CHECK(d_start(&d, NULL, NULL, NULL, NULL, SG_FAKE) == 0);
    d_phone(&d, p, 1);
    ph_wait_up(p, 1000);
    CHECK(stop_daemon(d.pid) == 0 && file_size(d.c.pid_path) < 0);
    CHECK(ph_wait_eof(p, 1000));
    ph_free(p);
}

/* ---------- hardening: secrets table, time bounds, loopback, uptime gate, bt-phone file, overlay ---------- */

static int ph_send_4e0e(phone *p, const uint8_t *bt, size_t btn, const char *id)
{
    uint8_t b[256];
    iap2_wr w;
    iap2_wr_init(&w, b, sizeof b);
    iap2_wr_msg_begin(&w, 0x4E0E);
    if (bt)
        iap2_wr_param(&w, 0, bt, btn);
    if (id)
        iap2_wr_param(&w, 1, id, strlen(id));
    return ph_send(p, b, iap2_wr_msg_end(&w));
}

static pid_t g_kpid;
static int fake_kill(pid_t pid, int sig)
{
    (void)sig;
    g_kpid = pid; /* the child is NOT killed: a process that ignores SIGKILL for a while */
    return 0;
}

static uint64_t ms_now64(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void test_secrets(void)
{
    char v[64];
    int i;
    printf("secrets table\n");
    CHECK(wlcp_log_open(P("sec.log"), 128 * 1024, WL_DEBUG, 0) == 0);
    wlcp_log_clear_secrets();
    wlcp_log_set_secret(WLCP_SECRET_SSID, "SsidFirst-1111");
    wlcp_log_set_secret(WLCP_SECRET_PASS, "PassFirst-1111");
    /* the same string twice takes one entry */
    wlcp_log_add_secret("dup-secret-AAAA");
    wlcp_log_add_secret("dup-secret-AAAA");
    wlcp_log_add_secret("SsidFirst-1111"); /* already pinned */
    CHECK(wlcp_log_secret_count() == 3);
    /* far more registrations than the table holds: nothing crashes, the table stays full, one warning, no value in the log */
    for (i = 0; i < 100; i++) {
        snprintf(v, sizeof v, "ring-secret-%03d", i);
        wlcp_log_add_secret(v);
    }
    CHECK(wlcp_log_secret_count() == WLCP_LOG_SECRETS_MAX - 2 && wlcp_log_secret_recycled() > 0); /* 2 of the 4 pinned slots are empty */
    CHECK(count_log(P("sec.log"), "log scrubber: secret table full") == 1 && !file_has(P("sec.log"), "ring-secret-"));
    /* the current SSID and passphrase are still masked after saturation */
    wlcp_log(WL_INFO, "values %s and %s end", "SsidFirst-1111", "PassFirst-1111");
    CHECK(!file_has(P("sec.log"), "SsidFirst-1111") && !file_has(P("sec.log"), "PassFirst-1111"));
    /* the newest ring entries are masked too (the oldest were recycled) */
    wlcp_log(WL_INFO, "ring %s", "ring-secret-099");
    CHECK(!file_has(P("sec.log"), "ring-secret-099"));
    /* new credentials replace the pinned ones and are masked at once, however full the ring is; the old SSID keeps being masked
     * while there is room */
    wlcp_log_set_secret(WLCP_SECRET_SSID, "SsidChanged-2222");
    wlcp_log_set_secret(WLCP_SECRET_PASS, "PassChanged-2222");
    wlcp_log(WL_INFO, "now %s and %s end", "SsidChanged-2222", "PassChanged-2222");
    CHECK(!file_has(P("sec.log"), "SsidChanged-2222") && !file_has(P("sec.log"), "PassChanged-2222"));
    CHECK(wlcp_log_secret_count() == WLCP_LOG_SECRETS_MAX - 2);
    for (i = 0; i < 100; i++) { /* a second flood does not push the current values out */
        snprintf(v, sizeof v, "flood-secret-%03d", i);
        wlcp_log_add_secret(v);
    }
    wlcp_log(WL_INFO, "again %s %s", "SsidChanged-2222", "PassChanged-2222");
    CHECK(!file_has(P("sec.log"), "SsidChanged-2222") && !file_has(P("sec.log"), "PassChanged-2222"));
    CHECK(count_log(P("sec.log"), "log scrubber: secret table full") == 1);
    /* emptying a slot (open network) */
    wlcp_log_set_secret(WLCP_SECRET_PASS, "");
    wlcp_log(WL_INFO, "plain %s", "PassChanged-2222-x");
    CHECK(!file_has(P("sec.log"), "PassChanged-2222-x")); /* an emptied slot hands its value to the ring: still masked */
    wlcp_log_set_secret(WLCP_SECRET_PHONE_BT, "AB");  /* too short: slot stays empty, no crash */
    wlcp_log_set_secret(99, "ignored-slot-value");      /* bad slot: ignored */
    wlcp_log_clear_secrets();
    CHECK(wlcp_log_secret_count() == 0);
    wlcp_log_close();
}

static void test_time_bounds(void)
{
    wlcp_conf c;
    iap2_wifi_cfg w;
    char why[120];
    uint64_t t0;
    unsigned ch = 0;
    printf("time bounds\n");
    fk_setup();
    CHECK(wlcp_log_open(P("tb.log"), 128 * 1024, WL_DEBUG, 0) == 0);
    rt_conf(&c);

    /* the four uaputl calls of one request share ONE limit: 4 x 400 ms of work does not fit into 1000 ms */
    fk_good();
    fk_file("sys_cfg_protocol", "slow", "1");
    fk_file("sys_cfg_channel", "slow", "1");
    fk_file("sys_cfg_ssid", "slow", "1");
    fk_file("sys_cfg_wpa_passphrase", "slow", "1");
    SETC(&c, "uaputl_timeout_ms", "1000");
    t0 = ms_now64();
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == -1 && strstr(why, "timeout"));
    CHECK(ms_now64() - t0 < 1600); /* not 4 x the limit; the limit plus the child reaping */
    CHECK(w.ssid[0] == 0 && w.passphrase[0] == 0);
    SETC(&c, "uaputl_timeout_ms", "5000"); /* with room it works */
    t0 = ms_now64();
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == 0 && !strcmp(w.ssid, RT_SSID));
    CHECK(ms_now64() - t0 >= 1500 && ms_now64() - t0 < 4500);
    fk_file("sys_cfg_protocol", "slow", NULL);
    fk_file("sys_cfg_channel", "slow", NULL);
    fk_file("sys_cfg_ssid", "slow", NULL);
    fk_file("sys_cfg_wpa_passphrase", "slow", NULL);
    /* the clock is per request: the next request starts fresh */
    SETC(&c, "uaputl_timeout_ms", "500");
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == 0);
    CHECK(wlcp_wifi_rt_channel(&c, &ch, why, sizeof why) == 0 && ch == 11);

    /* a child that does not die after SIGKILL: waited for at most ~500 ms, then abandoned; collected later without blocking */
    fk_good();
    fk_file("sys_cfg_channel", "hang", "1");
    wlcp_wifi_rt_set_kill_fn(fake_kill);
    t0 = ms_now64();
    CHECK(wlcp_wifi_rt_channel(&c, &ch, why, sizeof why) == -1 && strstr(why, "timeout"));
    CHECK(ms_now64() - t0 >= 900 && ms_now64() - t0 < 1800); /* 500 limit + 500 reap */
    CHECK(wlcp_wifi_rt_reap_abandoned() == 1 && file_has(P("tb.log"), "abandoned") && g_kpid > 0);
    wlcp_wifi_rt_set_kill_fn(NULL);
    kill(g_kpid, SIGKILL); /* now it really dies */
    {
        int k;
        for (k = 0; k < 100 && wlcp_wifi_rt_reap_abandoned() != 0; k++)
            msleep(10);
    }
    CHECK(wlcp_wifi_rt_reap_abandoned() == 0 && file_has(P("tb.log"), "abandoned child was collected"));
    fk_good();
    CHECK(wlcp_wifi_rt_channel(&c, &ch, why, sizeof why) == 0);

    /* while an abandoned child is alive no new uaputl starts: requests fail at once as busy (logged once); runs again after */
    fk_file("sys_cfg_channel", "hang", "1");
    wlcp_wifi_rt_set_kill_fn(fake_kill);
    CHECK(wlcp_wifi_rt_channel(&c, &ch, why, sizeof why) == -1 && wlcp_wifi_rt_abandoned_total() == 2);
    wlcp_wifi_rt_set_kill_fn(NULL);
    fk_good();
    fk_calls_reset("sys_cfg_channel");
    fk_calls_reset("sys_cfg_ssid");
    t0 = ms_now64();
    CHECK(wlcp_wifi_rt_channel(&c, &ch, why, sizeof why) == -1 && strstr(why, "busy") && wlcp_wifi_rt_busy());
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == -1 && strstr(why, "busy"));
    CHECK(ms_now64() - t0 < 200 && fk_calls("sys_cfg_channel") == 0 && fk_calls("sys_cfg_ssid") == 0);
    CHECK(count_in(P("tb.log"), "an abandoned child is still alive") == 1);
    kill(g_kpid, SIGKILL);
    {
        int k;
        for (k = 0; k < 100 && wlcp_wifi_rt_reap_abandoned() != 0; k++)
            msleep(10);
    }
    CHECK(!wlcp_wifi_rt_busy() && file_has(P("tb.log"), "no stuck child left, uaputl runs again"));
    CHECK(wlcp_wifi_rt_channel(&c, &ch, why, sizeof why) == 0 && ch == 11 && wlcp_wifi_rt_abandoned_untracked() == 0);

    /* one loop round: all uaputl runs share one uaputl_timeout_ms; a request with nothing left is deferred (nothing runs) */
    SETC(&c, "uaputl_timeout_ms", "500");
    wlcp_wifi_rt_round_begin();
    CHECK(wlcp_wifi_rt_bg_claim() == 1 && wlcp_wifi_rt_bg_claim() == 0); /* one background poll per round */
    fk_file("sta_list", "hang", "1");
    fk_calls_reset("sys_cfg_channel");
    t0 = ms_now64();
    CHECK(wlcp_wifi_rt_stations(&c, &ch, why, sizeof why) == -1 && strstr(why, "timeout") && !wlcp_wifi_rt_deferred());
    CHECK(wlcp_wifi_rt_channel(&c, &ch, why, sizeof why) == -1 && strstr(why, "deferred") && wlcp_wifi_rt_deferred());
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == -1 && wlcp_wifi_rt_deferred());
    CHECK(ms_now64() - t0 < 1300 && fk_calls("sys_cfg_channel") == 0); /* 500 + reap, not 3 x */
    fk_file("sta_list", "hang", NULL);
    wlcp_wifi_rt_round_begin(); /* next round: fresh budget and slot */
    CHECK(wlcp_wifi_rt_bg_claim() == 1);
    CHECK(wlcp_wifi_rt_channel(&c, &ch, why, sizeof why) == 0 && ch == 11 && !wlcp_wifi_rt_deferred());
    CHECK(wlcp_wifi_rt_read(&c, &w, why, sizeof why) == 0); /* fast runs share the round without trouble */
    wlcp_wifi_rt_round_end();
    CHECK(wlcp_wifi_rt_bg_claim() == 1 && wlcp_wifi_rt_bg_claim() == 1); /* outside the loop: no limits */
    while (wlcp_wifi_rt_reap_abandoned() != 0)
        msleep(10);

    /* the MFi budget: the whole signing stays inside budget_ms even though one transaction may take 2 s and there are 3 attempts */
    {
        static mfi_signer s;
        iap2_signer is;
        uint8_t sig[256];
        size_t n = 0;
        mfi_setup(&s, &g_fd);
        is = mfi_signer_iface(&s);
        g_fd.rd_nack_all = 1;
        CHECK(is.sign(is.ctx, CHAL, 20, sig, sizeof sig, &n) != 0);
        CHECK(g_fd.now <= 4000 + 100 && g_fd.now >= 3000); /* default budget 4000, not 3 x 2000 + pauses */
        mfi_setup(&s, &g_fd);
        s.prm.budget_ms = 1000;
        is = mfi_signer_iface(&s);
        g_fd.rd_nack_all = 1;
        CHECK(is.sign(is.ctx, CHAL, 20, sig, sizeof sig, &n) != 0);
        CHECK(g_fd.now <= 1000 + 100 && g_fd.unlocks == g_fd.locks);
        mfi_setup(&s, &g_fd);
        s.prm.budget_ms = 1000;
        g_fd.lock_never = 1; /* lock wait is bounded by the budget too (lock_ms 1000) */
        is = mfi_signer_iface(&s);
        CHECK(is.sign(is.ctx, CHAL, 20, sig, sizeof sig, &n) != 0 && g_fd.now <= 1100);
        mfi_setup(&s, &g_fd);
        is = mfi_signer_iface(&s);
        CHECK(is.sign(is.ctx, CHAL, 20, sig, sizeof sig, &n) == 0 && n == 128); /* the budget does not hurt a good signing */
    }
    /* the uaputl overall limit is the documented one */
    {
        wlcp_conf d;
        char err[100];
        wlcp_conf_defaults(&d);
        CHECK(d.uaputl_timeout_ms == 2000);
        CHECK(wlcp_conf_set(&d, "uaputl_timeout_ms", "30001", err, sizeof err) != 0);
        CHECK(wlcp_conf_set(&d, "uaputl_timeout_ms", "5001", err, sizeof err) != 0); /* the loop's heartbeat must keep beating */
        CHECK(wlcp_conf_set(&d, "uaputl_timeout_ms", "5000", err, sizeof err) == 0);
        CHECK(wlcp_conf_set(&d, "mfi_budget_ms", "6001", err, sizeof err) != 0);
        CHECK(!strcmp(d.heartbeat_path, "/ramdisk/wlcp/wlcpd.hb") && wlcp_conf_set(&d, "heartbeat_path", "", err, sizeof err) == 0 &&
              !d.heartbeat_path[0] && wlcp_conf_set(&d, "heartbeat_path", "rel/hb", err, sizeof err) != 0);
    }
    wlcp_log_close();
}

static void test_loopback_and_overlay(const char *bin)
{
    wlcp_conf c, base;
    char err[200], cmd[700], mainp[300], ovp[300];
    static const char *const bad[] = {"10.0.0.1", "0.0.0.0", "128.0.0.1", "192.168.1.5", "::1", "localhost", "", "126.255.255.255",
                                      "127.0.0", "1270.0.0.1"};
    static const char *const good[] = {"127.0.0.1", "127.0.0.5", "127.255.255.254"};
    unsigned i;
    printf("loopback and overlay\n");
    tconf(&base, 0);
    for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        c = base;
        snprintf(c.bridge_addr, sizeof c.bridge_addr, "%s", bad[i]);
        CHECK(wlcp_conf_validate(&c, err, sizeof err) != 0 && strstr(err, "loopback"));
    }
    for (i = 0; i < sizeof good / sizeof good[0]; i++) {
        c = base;
        CHECK(wlcp_conf_set(&c, "bridge_addr", good[i], err, sizeof err) == 0 && wlcp_conf_validate(&c, err, sizeof err) == 0);
    }
    /* uptime gate keys */
    wlcp_conf_defaults(&c);
    CHECK(c.wifi_chan_min_uptime_ms == 25000);
    CHECK(wlcp_conf_set(&c, "wifi_chan_min_uptime_ms", "0", err, sizeof err) == 0 && c.wifi_chan_min_uptime_ms == 0);
    CHECK(wlcp_conf_set(&c, "wifi_chan_min_uptime_ms", "600001", err, sizeof err) != 0);
    CHECK(!c.wifi_chan_uptime_skip_file[0]); /* default off (review 2026-12-17) */
    CHECK(wlcp_conf_set(&c, "wifi_chan_uptime_skip_file", "/ramdisk/wlcp/client-paused", err, sizeof err) == 0 &&
          !strcmp(c.wifi_chan_uptime_skip_file, "/ramdisk/wlcp/client-paused"));
    CHECK(wlcp_conf_set(&c, "wifi_chan_uptime_skip_file", "", err, sizeof err) == 0 && !c.wifi_chan_uptime_skip_file[0]);
    CHECK(wlcp_conf_set(&c, "wifi_chan_uptime_skip_file", "relative/path", err, sizeof err) != 0);
    CHECK(!strcmp(c.bt_phone_path, "/ramdisk/wlcp/bt-phone"));
    CHECK(wlcp_conf_set(&c, "bt_phone_path", "", err, sizeof err) == 0 && !c.bt_phone_path[0]);
    CHECK(wlcp_conf_set(&c, "bt_phone_path", "relative/x", err, sizeof err) != 0);

    /* overlay */
    snprintf(mainp, sizeof mainp, "%s", P("ov-main.conf"));
    snprintf(ovp, sizeof ovp, "%s", P("ov.conf"));
    put_file(mainp,
             "name = N\nmodel = M\nmanufacturer = X\nserial = SER1\nfirmware = 1\nhardware = 1\nbt_addr = 00:11:22:33:44:55\n"
             "wifi_ssid = Net\nwifi_passphrase = password123\nwifi_channel = 6\n"
             "send_start_session = no\nstart_port = 5000\nstart_source_version = 1\nstart_public_key = 00\nstart_ip = auto\n");
    put_file(ovp, "# Mac test\nsend_start_session = yes\nstart_ip = 192.168.7.9\nstart_port = 5001\n");
    wlcp_conf_defaults(&c);
    CHECK(wlcp_conf_load(&c, mainp, err, sizeof err) == 0 && c.start_ip_auto && !c.start_enabled && c.start_port == 5000);
    CHECK(wlcp_conf_load_overlay(&c, ovp, err, sizeof err) == 0 && wlcp_conf_validate(&c, err, sizeof err) == 0);
    CHECK(c.start_enabled && c.start_port == 5001 && !c.start_ip_auto && c.n_start_ip == 1 && !strcmp(c.start_ip[0], "192.168.7.9"));
    /* a literal list in the main file is replaced as a whole; several lines in the overlay add up; auto in the overlay replaces too */
    put_file(mainp,
             "name = N\nmodel = M\nmanufacturer = X\nserial = SER1\nfirmware = 1\nhardware = 1\nbt_addr = 00:11:22:33:44:55\n"
             "wifi_ssid = Net\nwifi_passphrase = password123\nwifi_channel = 6\n"
             "send_start_session = yes\nstart_port = 5000\nstart_source_version = 1\nstart_public_key = 00\n"
             "start_ip = 10.0.0.1\nstart_ip = 10.0.0.2\n");
    put_file(ovp, "start_ip = 192.168.7.9\n");
    wlcp_conf_defaults(&c);
    CHECK(wlcp_conf_load(&c, mainp, err, sizeof err) == 0 && c.n_start_ip == 2);
    CHECK(wlcp_conf_load_overlay(&c, ovp, err, sizeof err) == 0 && c.n_start_ip == 1 && !strcmp(c.start_ip[0], "192.168.7.9"));
    put_file(ovp, "start_ip = 192.168.7.9\nstart_ip = 192.168.7.10\n");
    wlcp_conf_defaults(&c);
    wlcp_conf_load(&c, mainp, err, sizeof err);
    CHECK(wlcp_conf_load_overlay(&c, ovp, err, sizeof err) == 0 && c.n_start_ip == 2 && !strcmp(c.start_ip[1], "192.168.7.10"));
    put_file(ovp, "start_ip = auto\n");
    wlcp_conf_defaults(&c);
    wlcp_conf_load(&c, mainp, err, sizeof err);
    CHECK(wlcp_conf_load_overlay(&c, ovp, err, sizeof err) == 0 && c.start_ip_auto && c.n_start_ip == 0 &&
          wlcp_conf_validate(&c, err, sizeof err) == 0);
    /* last value of a key wins */
    put_file(ovp, "start_port = 6000\nstart_port = 6001\n");
    wlcp_conf_defaults(&c);
    wlcp_conf_load(&c, mainp, err, sizeof err);
    CHECK(wlcp_conf_load_overlay(&c, ovp, err, sizeof err) == 0 && c.start_port == 6001 && c.n_start_ip == 2);
    /* any other key is a configuration error; values never appear in the message; a missing file is an error */
    put_file(ovp, "start_port = 5001\nwifi_passphrase = SecretOverlayValue\n");
    wlcp_conf_defaults(&c);
    wlcp_conf_load(&c, mainp, err, sizeof err);
    CHECK(wlcp_conf_load_overlay(&c, ovp, err, sizeof err) != 0 && strstr(err, "line 2") && strstr(err, "not allowed") &&
          !strstr(err, "SecretOverlayValue"));
    put_file(ovp, "bridge_addr = 10.1.1.1\n");
    CHECK(wlcp_conf_load_overlay(&c, ovp, err, sizeof err) != 0);
    put_file(ovp, "start_param = 1:u8:1\n");
    CHECK(wlcp_conf_load_overlay(&c, ovp, err, sizeof err) != 0);
    CHECK(wlcp_conf_load_overlay(&c, P("no-such-overlay"), err, sizeof err) != 0);
    /* the merged result is validated: send_start_session=yes without any address left is refused */
    put_file(ovp, "start_port = 5001\n");
    wlcp_conf_defaults(&c);
    put_file(mainp,
             "name = N\nmodel = M\nmanufacturer = X\nserial = SER1\nfirmware = 1\nhardware = 1\nbt_addr = 00:11:22:33:44:55\n"
             "wifi_ssid = Net\nwifi_passphrase = password123\nwifi_channel = 6\n"
             "send_start_session = no\nstart_source_version = 1\nstart_public_key = 00\nstart_ip = 10.0.0.1\n");
    wlcp_conf_load(&c, mainp, err, sizeof err);
    put_file(ovp, "send_start_session = yes\n");
    CHECK(wlcp_conf_load_overlay(&c, ovp, err, sizeof err) == 0 && wlcp_conf_validate(&c, err, sizeof err) != 0); /* no start_port */

    /* the binary: -o with -n */
    put_file(mainp,
             "name = N\nmodel = M\nmanufacturer = X\nserial = SER1\nfirmware = 1\nhardware = 1\nbt_addr = 00:11:22:33:44:55\n"
             "wifi_ssid = Net\nwifi_passphrase = password123\nwifi_channel = 6\n"
             "send_start_session = no\nstart_port = 5000\nstart_source_version = 1\nstart_public_key = 00\nstart_ip = auto\n");
    put_file(ovp, "send_start_session = yes\nstart_ip = 192.168.7.9\n");
    snprintf(cmd, sizeof cmd, "%s -c %s -o %s -n >/dev/null 2>&1", bin, mainp, ovp);
    CHECK(system(cmd) == 0);
    snprintf(cmd, sizeof cmd, "%s -c %s -n >/dev/null 2>&1", bin, mainp);
    CHECK(system(cmd) == 0);
    put_file(ovp, "name = Evil\n");
    snprintf(cmd, sizeof cmd, "%s -c %s -o %s -n >/dev/null 2>&1", bin, mainp, ovp);
    CHECK(system(cmd) != 0);
    snprintf(cmd, sizeof cmd, "%s -c %s -o %s/missing -n >/dev/null 2>&1", bin, mainp, g_dir);
    CHECK(system(cmd) != 0);
    snprintf(cmd, sizeof cmd, "%s -c %s -o >/dev/null 2>&1", bin, mainp); /* -o without a value: usage error */
    CHECK(system(cmd) != 0);
    /* a bridge_addr outside 127/8 in the file stops the binary */
    put_file(P("ov-bad.conf"), "bridge_addr = 10.0.0.1\n");
    snprintf(cmd, sizeof cmd, "cat %s %s > %s; %s -c %s -n >/dev/null 2>&1", mainp, P("ov-bad.conf"), P("ov-main2.conf"), bin, P("ov-main2.conf"));
    CHECK(system(cmd) != 0);
}

static void test_close_fds(void)
{
    pid_t pid;
    int st;
    printf("inherited descriptors\n");
    pid = fork();
    if (pid == 0) {
        int fds[2], bad = 0, k;
        if (pipe(fds))
            _exit(2);
        for (k = 0; k < 3; k++) {
            int d = dup(fds[0]);
            if (d < 0)
                _exit(2);
        }
        if (dup2(fds[1], 200) < 0)
            _exit(2);
        wlcpd_close_inherited_fds();
        for (k = 3; k < 256; k++)
            if (fcntl(k, F_GETFD) != -1 || errno != EBADF)
                bad++;
        if (fcntl(0, F_GETFD) == -1 || fcntl(1, F_GETFD) == -1 || fcntl(2, F_GETFD) == -1)
            bad++;
        _exit(bad ? 1 : 0);
    }
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

static void test_uptime_gate(void)
{
    mrig *r = &g_mr;
    iap2_carplay_start st;
    uint32_t t_reply;
    printf("uptime gate\n");
    fk_good();

    /* 0x5702 is held until the system uptime reaches wifi_chan_min_uptime_ms (injected clock: 10 s at start), settle rule off */
    obs_open(r, 1);
    SETC(&r->c, "wifi_chan_min_uptime_ms", "25000");
    SETC(&r->c, "wifi_chan_max_wait_ms", "60000");
    r->up_base = 10000 - g_now;
    CHECK(ph_wait_up(&g_ph, 500) && ph_to_auth_ok(&g_ph, 500));
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    ph_run(&g_ph, 6000, NULL, NULL);
    CHECK(ph_count(&g_ph, IAP2_ID_ACC_WIFI_CONFIG) == 0 && wlcp_session_phase(&r->s) == WP_WIFI_WAIT);
    CHECK(count_log(r->logp, "wifi request held: system uptime") == 1);
    CHECK(ph_wait(&g_ph, IAP2_ID_ACC_WIFI_CONFIG, 12000));
    t_reply = g_now;
    CHECK(r->up_base + t_reply >= 25000 && r->up_base + t_reply < 25000 + 600); /* sent as soon as the rule holds */
    CHECK(!g_ph.eof && no_secret(r->logp));
    mem_close(r);

    /* uptime already high: no wait at all */
    obs_open(r, 1);
    SETC(&r->c, "wifi_chan_min_uptime_ms", "25000");
    r->up_base = 100000 - g_now;
    CHECK(obs_to_wifi());
    CHECK(count_log(r->logp, "wifi request held") == 0);
    mem_close(r);

    /* off (0): no wait even at a tiny uptime */
    obs_open(r, 1);
    SETC(&r->c, "wifi_chan_min_uptime_ms", "0");
    r->up_base = 0;
    CHECK(obs_to_wifi());
    mem_close(r);

    /* bounded by the existing maximum wait: an uptime that never reaches the value is answered after wifi_chan_max_wait_ms */
    obs_open(r, 1);
    SETC(&r->c, "wifi_chan_min_uptime_ms", "600000");
    SETC(&r->c, "wifi_chan_max_wait_ms", "5000");
    r->up_base = 0;
    CHECK(ph_wait_up(&g_ph, 500) && ph_to_auth_ok(&g_ph, 500));
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    ph_run(&g_ph, 4000, NULL, NULL);
    CHECK(ph_count(&g_ph, IAP2_ID_ACC_WIFI_CONFIG) == 0);
    CHECK(ph_wait(&g_ph, IAP2_ID_ACC_WIFI_CONFIG, 3000) && file_has(r->logp, "answering anyway"));
    mem_close(r);

    /* together with the settle rule: both must hold */
    obs_open(r, 1);
    SETC(&r->c, "wifi_chan_min_uptime_ms", "8000");
    SETC(&r->c, "wifi_chan_settle_ms", "1000");
    SETC(&r->c, "wifi_chan_poll_ms", "500");
    SETC(&r->c, "wifi_chan_max_wait_ms", "30000");
    r->up_base = 0 - g_now + 1000; /* uptime 1 s at start */
    CHECK(ph_wait_up(&g_ph, 500) && ph_to_auth_ok(&g_ph, 500));
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    ph_run(&g_ph, 3000, NULL, NULL); /* the channel is settled after 1 s but the uptime is only ~4 s */
    CHECK(ph_count(&g_ph, IAP2_ID_ACC_WIFI_CONFIG) == 0);
    CHECK(ph_wait(&g_ph, IAP2_ID_ACC_WIFI_CONFIG, 8000));
    CHECK(r->up_base + g_now >= 8000);
    mem_close(r);

    /* the guard's marker "client Wi-Fi off" skips the uptime rule: the settle rule alone decides (uptime 1 s, settled after ~1 s) */
    put_file(P("client-paused"), "v=1\nt=3\nfirst=INACTIVE\n");
    obs_open(r, 1);
    SETC(&r->c, "wifi_chan_min_uptime_ms", "25000");
    SETC(&r->c, "wifi_chan_uptime_skip_file", P("client-paused"));
    SETC(&r->c, "wifi_chan_settle_ms", "1000");
    SETC(&r->c, "wifi_chan_poll_ms", "500");
    SETC(&r->c, "wifi_chan_max_wait_ms", "30000");
    r->up_base = 0 - g_now + 1000;
    CHECK(ph_wait_up(&g_ph, 500) && ph_to_auth_ok(&g_ph, 500));
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    CHECK(ph_wait(&g_ph, IAP2_ID_ACC_WIFI_CONFIG, 4000));
    CHECK(r->up_base + g_now < 8000 && count_log(r->logp, "wifi request held: system uptime") == 0);
    CHECK(count_log(r->logp, "before wifi_chan_min_uptime_ms 25000: the radio's Wi-Fi client is off") == 1 && no_secret(r->logp));
    /* 0x4301 is not held by the uptime rule either */
    ph_send_id(&g_ph, 0x4300);
    CHECK(ph_wait(&g_ph, 0x4301, 2000) && count_log(r->logp, "CarPlayStartSession held: system uptime") == 0);
    mem_close(r);

    /* the marker without the settle rule: nothing would watch the channel, so the uptime rule stays */
    obs_open(r, 1);
    SETC(&r->c, "wifi_chan_min_uptime_ms", "8000");
    SETC(&r->c, "wifi_chan_uptime_skip_file", P("client-paused"));
    SETC(&r->c, "wifi_chan_settle_ms", "0");
    SETC(&r->c, "wifi_chan_max_wait_ms", "30000");
    r->up_base = 0 - g_now + 1000;
    CHECK(ph_wait_up(&g_ph, 500) && ph_to_auth_ok(&g_ph, 500));
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    ph_run(&g_ph, 3000, NULL, NULL);
    CHECK(ph_count(&g_ph, IAP2_ID_ACC_WIFI_CONFIG) == 0 && count_log(r->logp, "wifi request held: system uptime") == 1);
    CHECK(ph_wait(&g_ph, IAP2_ID_ACC_WIFI_CONFIG, 8000) && r->up_base + g_now >= 8000);
    mem_close(r);

    /* the marker exists but the key is left at its default (empty = off): the uptime rule holds */
    obs_open(r, 1);
    SETC(&r->c, "wifi_chan_min_uptime_ms", "8000");
    SETC(&r->c, "wifi_chan_settle_ms", "1000");
    SETC(&r->c, "wifi_chan_poll_ms", "500");
    SETC(&r->c, "wifi_chan_max_wait_ms", "30000");
    CHECK(!r->c.wifi_chan_uptime_skip_file[0]);
    r->up_base = 0 - g_now + 1000;
    CHECK(ph_wait_up(&g_ph, 500) && ph_to_auth_ok(&g_ph, 500));
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    ph_run(&g_ph, 3000, NULL, NULL);
    CHECK(ph_count(&g_ph, IAP2_ID_ACC_WIFI_CONFIG) == 0 && count_log(r->logp, "wifi request held: system uptime") == 1);
    CHECK(ph_wait(&g_ph, IAP2_ID_ACC_WIFI_CONFIG, 8000) && r->up_base + g_now >= 8000);
    mem_close(r);
    unlink(P("client-paused"));

    /* the skip file configured but absent (the guard has not switched the client off): the uptime rule holds as before */
    obs_open(r, 1);
    SETC(&r->c, "wifi_chan_min_uptime_ms", "8000");
    SETC(&r->c, "wifi_chan_uptime_skip_file", P("client-paused"));
    SETC(&r->c, "wifi_chan_settle_ms", "1000");
    SETC(&r->c, "wifi_chan_poll_ms", "500");
    SETC(&r->c, "wifi_chan_max_wait_ms", "30000");
    r->up_base = 0 - g_now + 1000;
    CHECK(ph_wait_up(&g_ph, 500) && ph_to_auth_ok(&g_ph, 500));
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    ph_run(&g_ph, 3000, NULL, NULL);
    CHECK(ph_count(&g_ph, IAP2_ID_ACC_WIFI_CONFIG) == 0);
    CHECK(ph_wait(&g_ph, IAP2_ID_ACC_WIFI_CONFIG, 8000) && r->up_base + g_now >= 8000);
    mem_close(r);

    /* 0x4301 is held by the same rule (the uptime is lowered by hand after the Wi-Fi reply to isolate this gate) */
    fk_good();
    obs_open(r, 1);
    SETC(&r->c, "wifi_chan_min_uptime_ms", "25000");
    SETC(&r->c, "wifi_chan_max_wait_ms", "60000");
    r->up_base = 100000 - g_now;
    CHECK(obs_to_wifi());
    r->up_base = 5000 - g_now;
    ph_send_id(&g_ph, 0x4300);
    ph_run(&g_ph, 3000, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x4301) == 0 && count_log(r->logp, "CarPlayStartSession held: system uptime") == 1);
    r->up_base = 100000 - g_now;
    CHECK(ph_wait(&g_ph, 0x4301, 2000) && last_start(&st));
    mem_close(r);
    fk_good();

    /* wifi_source=config: the hotspot is not ours to watch, the rule does not apply */
    mem_open(r, "send_start_session", "no", 1);
    SETC(&r->c, "wifi_chan_min_uptime_ms", "25000");
    r->up_base = 0;
    CHECK(ph_wait_up(&g_ph, 500) && ph_happy(&g_ph, 500));
    mem_close(r);
}

static void test_bt_phone(void)
{
    mrig *r = &g_mr;
    char bt[64], id[160], bt2[64], id2[160], longid[140];
    unsigned long long ts, ts2;
    char p[300];
    uint8_t raw[6] = {0x0a, 0x1b, 0x2c, 0x3d, 0x4e, 0x5f};
    int i;
    printf("bt-phone file\n");
    snprintf(p, sizeof p, "%s", P("bt-phone")); /* P() reuses a few buffers */

    /* writer: format, mode, atomic replace, no temp file left, failure leaves nothing */
    unlink(p);
    CHECK(wlcp_btphone_write(p, NULL, NULL, 123456789012ull, NULL, NULL) == 0);
    CHECK(read_btp(bt, id, &ts) && !strcmp(bt, "-") && !strcmp(id, "-") && ts == 123456789012ull);
    {
        struct stat sb;
        CHECK(stat(p, &sb) == 0 && (sb.st_mode & 0777) == 0600);
    }
    put_file(P("bt-phone.tmp"), "stale leftover\n");
    CHECK(wlcp_btphone_write(p, "AA:BB:CC:DD:EE:FF", "usb-1", 5, NULL, NULL) == 0 && access(P("bt-phone.tmp"), F_OK) != 0);
    CHECK(read_btp(bt, id, &ts) && !strcmp(bt, "AA:BB:CC:DD:EE:FF") && !strcmp(id, "usb-1") && ts == 5);
    for (i = 0; i < 300; i++) { /* a reader never sees a partial line */
        CHECK(wlcp_btphone_write(p, "AA:BB:CC:DD:EE:FF", "usb-1", (uint64_t)i * 1000, NULL, NULL) == 0);
        if (!read_btp(bt, id, &ts)) {
            CHECK(0 && "torn read");
            break;
        }
    }
    {
        uint64_t w = 4242;
        const uint8_t m[6] = {0x02, 0xab, 0x00, 0x11, 0x22, 0x33};
        CHECK(wlcp_btphone_write(p, "AA:BB:CC:DD:EE:FF", "usb-1", 5000, &w, m) == 0);
        CHECK(read_btp(bt, id, &ts) && ts == 5000 && g_btp_have_wts && g_btp_wts == 4242 && !strcmp(g_btp_mac, "02:ab:00:11:22:33"));
        CHECK(wlcp_btphone_write(p, "AA:BB:CC:DD:EE:FF", "usb-1", 5000, &w, NULL) == 0);
        CHECK(read_btp(bt, id, &ts) && g_btp_wts == 4242 && !g_btp_mac[0]);
    }
    CHECK(wlcp_btphone_write(P("no-dir/bt-phone"), "AA:BB:CC:DD:EE:FF", "x", 1, NULL, NULL) == -1 && access(P("no-dir"), F_OK) != 0);
    CHECK(wlcp_btphone_write("", "AA:BB:CC:DD:EE:FF", "x", 1, NULL, NULL) == -1);
    wlcp_btphone_remove(p);
    CHECK(access(p, F_OK) != 0 && access(P("bt-phone.tmp"), F_OK) != 0);
    wlcp_btphone_remove(p); /* absent: no error, no crash */

    /* parsers */
    {
        iap2_param q;
        char o[WLCP_BTPHONE_BT_LEN + 1], idc[WLCP_BTPHONE_ID_MAX + 1];
        static const char t1[] = "aa:bb:cc:dd:ee:ff", t2[] = "AA-BB-CC-DD-EE-0f", t3[] = "aabbccddee0f", t4[] = "aa:bb:cc:dd:ee";
        q.id = 0;
        q.data = (const uint8_t *)t1;
        q.len = 17;
        CHECK(wlcp_btphone_parse_bt(&q, o) == 0 && !strcmp(o, "AA:BB:CC:DD:EE:FF"));
        q.len = 18; /* trailing NUL */
        CHECK(wlcp_btphone_parse_bt(&q, o) == 0 && !strcmp(o, "AA:BB:CC:DD:EE:FF"));
        q.data = (const uint8_t *)t2;
        q.len = 17;
        CHECK(wlcp_btphone_parse_bt(&q, o) == 0 && !strcmp(o, "AA:BB:CC:DD:EE:0F"));
        q.data = (const uint8_t *)t3;
        q.len = 12;
        CHECK(wlcp_btphone_parse_bt(&q, o) == 0 && !strcmp(o, "AA:BB:CC:DD:EE:0F"));
        q.data = raw;
        q.len = 6;
        CHECK(wlcp_btphone_parse_bt(&q, o) == 0 && !strcmp(o, "0A:1B:2C:3D:4E:5F"));
        q.data = (const uint8_t *)t4;
        q.len = 14;
        CHECK(wlcp_btphone_parse_bt(&q, o) == -1);
        q.data = (const uint8_t *)"zz:bb:cc:dd:ee:ff";
        q.len = 17;
        CHECK(wlcp_btphone_parse_bt(&q, o) == -1);
        q.len = 0;
        CHECK(wlcp_btphone_parse_bt(&q, o) == -1);
        q.data = (const uint8_t *)"a b/c!d_e.f:g-h\xc3\xa9";
        q.len = 18;
        wlcp_btphone_clean_id(&q, idc);
        CHECK(!strcmp(idc, "abcd_e.f:g-h"));
        q.data = (const uint8_t *)"!!! ///";
        q.len = 7;
        wlcp_btphone_clean_id(&q, idc);
        CHECK(!strcmp(idc, "-"));
        memset(longid, 'k', sizeof longid - 1);
        longid[sizeof longid - 1] = 0;
        q.data = (const uint8_t *)longid;
        q.len = strlen(longid);
        wlcp_btphone_clean_id(&q, idc);
        CHECK(strlen(idc) == 64);
        wlcp_btphone_mask("AA:BB:CC:DD:EE:FF", o);
        CHECK(!strcmp(o, "AA:BB:..:..:..:FF"));
        wlcp_btphone_mask("nonsense", o);
        CHECK(!strcmp(o, "-"));
    }

    /* session: not before authentication; "bt=- id=-" at auth success; rewritten by 0x4E0E; refreshed every 5 s */
    unlink(p);
    mem_open(r, NULL, NULL, 1);
    r->up_base = 7000 - g_now; /* uptime 7000 at start */
    CHECK(ph_wait_up(&g_ph, 500));
    ph_send_id(&g_ph, IAP2_ID_START_IDENTIFICATION);
    ph_send_id(&g_ph, IAP2_ID_IDENTIFICATION_ACCEPTED);
    ph_run(&g_ph, 100, NULL, NULL);
    CHECK(access(p, F_OK) != 0);
    CHECK(ph_to_auth_ok(&g_ph, 500));
    CHECK(read_btp(bt, id, &ts) && !strcmp(bt, "-") && !strcmp(id, "-"));
    CHECK(ts >= 7000 && ts < r->up_base + g_now + 1 && ts + 1000 > r->up_base + g_now - 200); /* the injected monotonic clock */
    {
        uint8_t bad[3] = {1, 2, 3};
        ph_send_4e0e(&g_ph, bad, 3, NULL); /* unparseable: still "-" */
        ph_run(&g_ph, 60, NULL, NULL);
        CHECK(read_btp(bt, id, &ts) && !strcmp(bt, "-") && !strcmp(id, "-"));
    }
    ph_send_4e0e(&g_ph, (const uint8_t *)"a0:b1:c2:d3:e4:f5", 17, "iPhone UDID/12:ab");
    ph_run(&g_ph, 60, NULL, NULL);
    CHECK(read_btp(bt, id, &ts) && !strcmp(bt, "A0:B1:C2:D3:E4:F5") && !strcmp(id, "iPhoneUDID12:ab"));
    /* masked in the log, the address and the id are registered as secrets */
    CHECK(file_has(r->logp, "A0:B1:..:..:..:F5") && !file_has(r->logp, "A0:B1:C2:D3:E4:F5") && !file_has(r->logp, "a0:b1:c2:d3:e4:f5") &&
          !file_has(r->logp, "iPhoneUDID12"));
    wlcp_log(WL_INFO, "probe %s %s %s", "A0:B1:C2:D3:E4:F5", "a0:b1:c2:d3:e4:f5", "iPhoneUDID12:ab");
    CHECK(!file_has(r->logp, "A0:B1:C2:D3:E4:F5") && !file_has(r->logp, "a0:b1:c2:d3:e4:f5") && !file_has(r->logp, "iPhoneUDID12"));
    /* refresh: ts_ms follows the clock every 5 s, nothing else changes */
    ts2 = ts;
    ph_run(&g_ph, 5200, NULL, NULL);
    CHECK(read_btp(bt2, id2, &ts2) && !strcmp(bt2, bt) && !strcmp(id2, id) && ts2 > ts && ts2 - ts >= 4800 && ts2 - ts <= 5500);
    ph_run(&g_ph, 5200, NULL, NULL);
    CHECK(read_btp(bt2, id2, &ts) && ts > ts2 && ts - ts2 >= 4800 && ts - ts2 <= 5500);
    /* 0x4E0E with other values rewrites it; a missing parameter 0 gives "-" for the address */
    ph_send_4e0e(&g_ph, NULL, 0, "only-usb-id");
    ph_run(&g_ph, 60, NULL, NULL);
    CHECK(read_btp(bt2, id2, &ts2) && !strcmp(bt2, "-") && !strcmp(id2, "only-usb-id"));
    ph_send_4e0e(&g_ph, raw, 6, longid);
    ph_run(&g_ph, 60, NULL, NULL);
    CHECK(read_btp(bt2, id2, &ts2) && !strcmp(bt2, "0A:1B:2C:3D:4E:5F") && strlen(id2) == 64);
    /* link closes: the file is left as it is and is no longer refreshed */
    {
        char *before, *after;
        before = slurp(p);
        wlcp_session_close(&r->s, "test: phone gone");
        g_now += 20000;
        wlcp_session_poll(&r->s, g_now);
        after = slurp(p);
        CHECK(strlen(before) > 20 && !strcmp(before, after));
        free(before);
        free(after);
    }
    mem_close(r);
    CHECK(access(P("bt-phone.tmp"), F_OK) != 0);

    /* 0x4E0E before authentication: kept, written at auth success */
    unlink(p);
    mem_open(r, NULL, NULL, 1);
    CHECK(ph_wait_up(&g_ph, 500));
    ph_send_id(&g_ph, IAP2_ID_START_IDENTIFICATION);
    ph_send_id(&g_ph, IAP2_ID_IDENTIFICATION_ACCEPTED);
    ph_send_4e0e(&g_ph, (const uint8_t *)"aabbccddeeff", 12, "usbX");
    ph_run(&g_ph, 100, NULL, NULL);
    CHECK(access(p, F_OK) != 0);
    CHECK(ph_to_auth_ok(&g_ph, 500));
    CHECK(read_btp(bt, id, &ts) && !strcmp(bt, "AA:BB:CC:DD:EE:FF") && !strcmp(id, "usbX"));
    mem_close(r);

    /* a new link forgets the old phone */
    mem_open(r, NULL, NULL, 1);
    CHECK(mem_to_auth_done(r));
    CHECK(read_btp(bt, id, &ts) && !strcmp(bt, "-") && !strcmp(id, "-"));
    mem_close(r);

    /* off: empty path, no file */
    unlink(p);
    mem_open(r, "bt_phone_path", "", 1);
    CHECK(mem_to_auth_done(r));
    ph_send_4e0e(&g_ph, (const uint8_t *)"aabbccddeeff", 12, "usbX");
    ph_run(&g_ph, 5500, NULL, NULL);
    CHECK(access(p, F_OK) != 0 && access(P("bt-phone.tmp"), F_OK) != 0);
    mem_close(r);

    /* unwritable path: one warning, no crash, the session goes on */
    mem_open(r, "bt_phone_path", "/nonexistent-dir-wlcp/bt-phone", 1);
    CHECK(mem_to_auth_done(r));
    ph_run(&g_ph, 11000, NULL, NULL);
    CHECK(count_log(r->logp, "bt-phone file cannot be written") == 1 && !g_ph.eof);
    mem_close(r);

    /* the daemon: a stale file is removed at start, the file exists while a phone is authenticated, removed at a clean exit */
    {
        drig d;
        phone *ph = &g_ph;
        unlink(p);
        put_file(p, "v=1 bt=11:22:33:44:55:66 id=stale ts_ms=1\n");
        CHECK(d_start(&d, NULL, NULL, NULL, NULL, SG_FAKE) == 0);
        CHECK(access(p, F_OK) != 0);
        d_phone(&d, ph, 1);
        CHECK(ph_wait_up(ph, 1000) && ph_to_auth_ok(ph, 1500));
        CHECK(wait_log(d.logp, "AuthenticationSucceeded", 1000));
        {
            uint32_t end = real_ms() + 1000;
            while (access(p, F_OK) != 0 && (int32_t)(end - real_ms()) > 0)
                msleep(10);
        }
        CHECK(read_btp(bt, id, &ts));
        ph_free(ph);
        CHECK(wait_log(d.logp, "bridge connection closed", 1000));
        CHECK(access(p, F_OK) == 0); /* link closed: left as is */
        CHECK(stop_daemon(d.pid) == 0);
        CHECK(access(p, F_OK) != 0 && access(P("bt-phone.tmp"), F_OK) != 0);
        CHECK(!file_has(d.logp, "11:22:33:44:55:66"));
    }
}

static int test_binary(const char *bin)
{
    /* the real binary: refuses a bad config and, on a host, to run without a signer; -n checks a config */
    char cmd[600], path[300];
    FILE *f;
    int rc;
    printf("binary\n");
    snprintf(path, sizeof path, "%s", P("bin.conf"));
    f = fopen(path, "w");
    fputs("name=x\n", f);
    fclose(f);
    snprintf(cmd, sizeof cmd, "%s -c %s -n >/dev/null 2>&1", bin, path);
    rc = system(cmd);
    CHECK(rc != 0);
    snprintf(cmd, sizeof cmd, "%s -c wlcpd.conf.example -n >/dev/null 2>&1 || %s -c ../wlcpd.conf.example -n >/dev/null 2>&1", bin, bin);
    CHECK(system(cmd) == 0);
    snprintf(cmd, sizeof cmd, "%s -c %s/nonexistent >/dev/null 2>&1", bin, g_dir);
    CHECK(system(cmd) != 0);
    snprintf(cmd, sizeof cmd, "%s -x >/dev/null 2>&1", bin);
    CHECK(system(cmd) != 0);
    return 0;
}

/* ---------- the iAP2 link inside the AirPlay session (session_port) ---------- */

static phone g_ph2;
static int msg_u16(phone *p, int i, uint16_t pid, uint16_t *v)
{
    iap2_msg_view m;
    iap2_param q;
    return i >= 0 && !iap2_msg_parse(p->rmsg[i], p->rlen[i], &m) && iap2_param_find(m.params, m.params_len, pid, &q) == 1 &&
           !iap2_param_u16(&q, v);
}
static int has_id(const uint16_t *ids, unsigned n, uint16_t id)
{
    unsigned i;
    for (i = 0; i < n; i++)
        if (ids[i] == id)
            return 1;
    return 0;
}
static int send_rg_update(phone *p, uint16_t id, uint16_t comp)
{
    uint8_t b[128];
    iap2_wr w;
    iap2_wr_init(&w, b, sizeof b);
    iap2_wr_msg_begin(&w, id);
    iap2_wr_param_u16(&w, 0, comp);
    iap2_wr_param_u8(&w, 1, 1);
    iap2_wr_param_str(&w, 3, "Hidden Street 7");
    iap2_wr_param_str(&w, 4, "Secret Destination");
    return ph_send(p, b, iap2_wr_msg_end(&w));
}

static void test_session_memory(void)
{
    mrig *r = &g_mr;
    uint8_t id_bt[1200], id_se[1200];
    size_t n_bt = 0, n_se = 0;
    int i;
    uint16_t v;
    iap2_ident idt;
    printf("session link (memory)\n");

    /* reference: the identification the Bluetooth session sends */
    g_mem_transport = WLCP_TR_BT;
    mem_open(r, NULL, NULL, 1);
    CHECK(mem_to_auth_done(r));
    i = ph_last(&g_ph, IAP2_ID_IDENTIFICATION_INFORMATION);
    if (i >= 0) {
        n_bt = g_ph.rlen[i];
        memcpy(id_bt, g_ph.rmsg[i], n_bt);
    }
    mem_close(r);

    /* 1. we start at once: detect bytes and SYN with the Wi-Fi (zero-ack) values; the phone answers, the link is up */
    g_mem_transport = WLCP_TR_SESSION;
    unlink(P("bt-phone"));
    unlink(P("session-iap2"));
    mem_open(r, NULL, NULL, 0);
    CHECK(g_q_to_phone.cnt >= 2 && g_q_to_phone.n[g_q_to_phone.head] == 6 &&
          !memcmp(g_q_to_phone.d[g_q_to_phone.head], iap2_detect_seq, 6));
    CHECK(ph_wait_up(&g_ph, 30)); /* no link_wait_ms: our SYN went out with the detect bytes */
    CHECK(wlcp_session_phase(&r->s) == WP_IDENT_WAIT && r->s.link.neg.retrans_ms == 0 && r->s.link.neg.max_retrans == 0);
    CHECK(g_ph.l.neg.retrans_ms == 0 && g_ph.l.neg.max_outstanding == 4); /* the phone took our values */
    CHECK(file_has(r->logp, "link profile wifi (zero-ack): 4 outstanding, max packet 65535, retransmission 0 ms x 0"));
    CHECK(file_has(r->logp, "phase CLOSED -> LINK_SYNC (session link connected)") && file_has(r->logp, "we sent the first SYN"));
    /* 2. identification (byte for byte the Bluetooth one), authentication with the fake signer, 0x5702 -> 0x5703 */
    CHECK(ph_happy(&g_ph, 500));
    i = ph_last(&g_ph, IAP2_ID_IDENTIFICATION_INFORMATION);
    if (i >= 0) {
        n_se = g_ph.rlen[i];
        memcpy(id_se, g_ph.rmsg[i], n_se);
    }
    CHECK(n_bt > 0 && n_se == n_bt && !memcmp(id_se, id_bt, n_bt));
    CHECK(check_ident_msg(&g_ph, &r->c) && check_auth_msgs(&g_ph) && check_wifi_msg(&g_ph, &r->c));
    CHECK(wlcp_session_phase(&r->s) == WP_AVAIL_WAIT);
    CHECK(file_has(r->logp, "the phone is identified and authenticated on the session link"));
    CHECK(file_has(P("session-iap2"), "v=1\nstate=authenticated\nts_ms="));
    CHECK(file_size(P("bt-phone")) < 0); /* a Bluetooth duty */
    CHECK(!file_has(r->logp, "hotspot stations") && !file_has(r->logp, "pairing window"));
    /* the phone asks again: answered again with the same values */
    ph_send_id(&g_ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    CHECK(ph_wait_n(&g_ph, IAP2_ID_ACC_WIFI_CONFIG, 2, 300) && check_wifi_msg(&g_ph, &r->c));
    /* 3. 0x4300: no 0x4301 here, even with send_start_session and the gate open */
    SETC(&r->c, "send_start_session", "yes");
    r->gate = 1;
    ph_send_id(&g_ph, 0x4300);
    ph_run(&g_ph, 2000, NULL, NULL);
    CHECK(ph_count(&g_ph, 0x4301) == 0 && file_has(r->logp, "no CarPlayStartSession sent here (session_start_on_avail = no)"));
    /* 4. no limit after authentication (the AirPlay session ends the link) */
    ph_run(&g_ph, 20000, NULL, NULL);
    CHECK(!g_ph.eof && wlcp_session_want_close(&r->s) == NULL && !file_has(r->logp, "timeout in phase"));
    /* 5. a detect sequence from the phone on the live link: a new link on the same connection, identification and auth again */
    q_push(&g_q_to_sess, iap2_detect_seq, 6);
    ph_run(&g_ph, 50, NULL, NULL);
    CHECK(file_has(r->logp, "a new link is started (restart 1 of at most 30)") && file_has(P("session-iap2"), "state=restarting"));
    CHECK(iap2_link_get_state(&g_ph.l) == IAP2_LINK_UP && wlcp_session_phase(&r->s) == WP_IDENT_WAIT && !g_ph.eof);
    CHECK(ph_happy(&g_ph, 500) && ph_count(&g_ph, IAP2_ID_IDENTIFICATION_INFORMATION) == 2 && ph_count(&g_ph, IAP2_ID_AUTH_RESPONSE) == 2);
    CHECK(file_has(P("session-iap2"), "state=authenticated"));
    /* 5b. the phone restarts with its detect sequence and its SYN in one write: the link restarts and the SYN is answered from
       that same input (SYN+ACK at once, no waiting for our 500 ms SYN resend) */
    {
        wlcp_session *ss = g_ph.sess;
        uint8_t *d = NULL, in[128];
        size_t n = 0, k = 0;
        unsigned j, synack = 0;
        ph_free(&g_ph);
        ph_init(&g_ph, 100);
        g_ph.sess = ss;
        g_ph.l.zero_ack = 1;
        iap2_link_start(&g_ph.l, g_now); /* the phone's new SYN, queued for the session as one chunk */
        CHECK(g_q_to_sess.cnt == 1 && q_pop(&g_q_to_sess, &d, &n) && n + 6 <= sizeof in);
        if (n + 6 > sizeof in)
            n = 0;
        memcpy(in, iap2_detect_seq, 6);
        if (n)
            memcpy(in + 6, d, n);
        free(d);
        q_clear(&g_q_to_phone);
        wlcp_session_input(&r->s, in, 6 + n, g_now); /* one read: DETECT + SYN */
        CHECK(file_has(r->logp, "a new link is started (restart 2 of at most 30)") &&
              file_has(r->logp, "bytes after the detect sequence go to the new link") && file_has(P("session-iap2"), "state=restarting"));
        for (j = 0; j < g_q_to_phone.cnt; j++) {
            const uint8_t *b = g_q_to_phone.d[(g_q_to_phone.head + j) % QN];
            size_t m = g_q_to_phone.n[(g_q_to_phone.head + j) % QN];
            for (k = 0; k + IAP2_HDR_LEN <= m; k++)
                if (b[k] == 0xFF && b[k + 1] == 0x5A && b[k + 4] == (IAP2_CTRL_SYN | IAP2_CTRL_ACK) && b[k + 6] == 0x31)
                    synack++;
        }
        CHECK(synack == 1); /* answered at once, before any time passed */
        CHECK(iap2_link_get_state(&r->s.link) == IAP2_LINK_UP);
        CHECK(ph_wait_up(&g_ph, 30) && ph_happy(&g_ph, 500) && !g_ph.eof);
        CHECK(ph_count(&g_ph, IAP2_ID_IDENTIFICATION_INFORMATION) == 1 && file_has(P("session-iap2"), "state=authenticated"));
    }
    mem_close(r);
    CHECK(file_has(P("session-iap2"), "state=closed"));

    /* 5c. "closed" cannot be written (a directory where the temporary file goes): the file of the live link goes, for the bridge
       library no file is the end of the session too */
    mem_open(r, NULL, NULL, 0);
    CHECK(ph_wait_up(&g_ph, 50) && ph_happy(&g_ph, 500) && file_has(P("session-iap2"), "state=authenticated"));
    CHECK(mkdir(P("session-iap2.new"), 0755) == 0);
    mem_close(r);
    CHECK(file_size(P("session-iap2")) < 0 && count_in(r->logp, "session state file not written") == 1);
    rmdir(P("session-iap2.new"));

    /* 6. session_start_on_avail = yes: 0x4300 is answered as on Bluetooth */
    mem_open(r, "session_start_on_avail", "yes", 0);
    SETC(&r->c, "send_start_session", "yes");
    r->gate = 1;
    CHECK(ph_wait_up(&g_ph, 50) && ph_happy(&g_ph, 500));
    ph_send_id(&g_ph, 0x4300);
    CHECK(ph_wait(&g_ph, 0x4301, 1000));
    mem_close(r);

    /* 7. WIFI_WAIT without a limit here (Bluetooth closes after wifi_wait_timeout_ms) */
    mem_open(r, "wifi_wait_timeout_ms", "3000", 0);
    CHECK(ph_wait_up(&g_ph, 50) && ph_to_auth_ok(&g_ph, 500) && wlcp_session_phase(&r->s) == WP_WIFI_WAIT);
    ph_run(&g_ph, 8000, NULL, NULL);
    CHECK(!g_ph.eof && !file_has(r->logp, "timeout in phase"));
    mem_close(r);

    /* 8. silent phone: SYN every 500 ms, link_sync_timeout_ms (3000 here) ends it */
    mem_open(r, NULL, NULL, 0);
    g_ph.drop_tx = 100000;
    ph_run(&g_ph, 2020, NULL, NULL);
    CHECK(g_ph.l.st_rx_pkts == 5 && !g_ph.eof); /* 0, 500, 1000, 1500, 2000 */
    ph_run(&g_ph, 1100, NULL, NULL);
    CHECK(g_ph.eof && file_has(r->logp, "timeout in phase LINK_SYNC"));
    mem_close(r);

    /* 8b. airplayd hands over phone bytes it held before the connection: the phone's detect and its own SYN come first; the SYNs
       cross and the link still comes up once, with consistent sequence numbers */
    mem_open(r, NULL, NULL, 0);
    q_push(&g_q_to_sess, iap2_detect_seq, 6);
    iap2_link_start(&g_ph.l, g_now);
    CHECK(ph_wait_up(&g_ph, 100));
    CHECK(ph_happy(&g_ph, 500));
    CHECK(check_auth_msgs(&g_ph) && check_wifi_msg(&g_ph, &r->c));
    CHECK(!file_has(r->logp, "a new link is started") && !g_ph.eof && r->s.link.control_id == 10 && g_ph.l.control_id == 10);
    mem_close(r);

    /* 9. session_link_profile = bt: the Bluetooth values in the SYN */
    mem_open(r, "session_link_profile", "bt", 0);
    CHECK(ph_wait_up(&g_ph, 50) && r->s.link.neg.retrans_ms == 100 && file_has(r->logp, "link profile bt"));
    mem_close(r);

    /* 10. route guidance: component in the identification, ids in the lists, 0x5200 names it, updates logged as structure */
    mem_open(r, "ident_route_guidance", "yes", 0);
    SETC(&r->c, "send_subscriptions", "yes");
    {
        char err[100];
        CHECK(wlcp_conf_validate(&r->c, err, sizeof err) == 0);
    }
    CHECK(ph_wait_up(&g_ph, 50) && ph_happy(&g_ph, 500));
    i = ph_last(&g_ph, IAP2_ID_IDENTIFICATION_INFORMATION);
    CHECK(i >= 0 && !iap2_ident_parse(g_ph.rmsg[i], g_ph.rlen[i], &idt) && idt.rg.present && idt.rg.id == 3 &&
          !strcmp(idt.rg.name, "Test Unit") && idt.rg.limit[0] == 128);
    CHECK(has_id(idt.sent, idt.n_sent, 0x5200) && has_id(idt.sent, idt.n_sent, 0x5203) && has_id(idt.recv, idt.n_recv, 0x5201) &&
          has_id(idt.recv, idt.n_recv, 0x5202) && has_id(idt.recv, idt.n_recv, 0x5204));
    CHECK(ph_count(&g_ph, 0x5200) == 1 && msg_u16(&g_ph, ph_last(&g_ph, 0x5200), 0, &v) && v == 3);
    CHECK(ph_count(&g_ph, 0x5000) == 1 && ph_count(&g_ph, 0x4154) == 1);
    CHECK(file_has(r->logp, "StartRouteGuidanceUpdates sent for route guidance component 3"));
    send_rg_update(&g_ph, 0x5201, 3);
    send_rg_update(&g_ph, 0x5202, 3);
    send_rg_update(&g_ph, 0x5204, 3);
    ph_run(&g_ph, 100, NULL, NULL);
    CHECK(file_has(r->logp, "metadata 0x5201 RouteGuidanceUpdate #1, component 3, ") &&
          file_has(r->logp, "metadata 0x5202 RouteGuidanceManeuverUpdate #1, component 3, ") &&
          file_has(r->logp, "metadata 0x5204 LaneGuidanceInformation #1, component 3, "));
    CHECK(!file_has(r->logp, "Hidden Street") && !file_has(r->logp, "Secret Destination") && !file_has(r->logp, "unhandled message 0x52"));
    /* V5-11: the three updates are in the cluster's mailbox, as sent, the component shown as 16 */
    {
        static mbox mb;
        const uint8_t *d;
        unsigned n;
        CHECK(file_has(r->logp, "route guidance mailbox: started (component 3 shown as 16)"));
        CHECK(mb_load(P("wl-rg/latest.bin"), &mb) == 0 && mb.seq == 3 && mb.id[0] == 0x5201 && mb.id[1] == 0x5202 && mb.id[2] == 0x5204 &&
              mb_comp(&mb, 0) == 16 && mb_comp(&mb, 2) == 16 && mb_param(&mb, 0, 3, &d, &n) && n == 16 && !memcmp(d, "Hidden Street 7", 16));
        put_file(P("wl-rg/adapter-status.txt"), "consumer\n");
        mem_close(r); /* the session link closes: route state 0 once */
        CHECK(mb_load(P("wl-rg/latest.bin"), &mb) == 0 && mb.seq == 4 && mb.id[3] == 0x5201 && mb_comp(&mb, 3) == 16 &&
              mb_param(&mb, 3, 1, &d, &n) && n == 1 && d[0] == 0);
        CHECK(wlcp_rg_poll(&r->rg, g_now + WLCP_RG_END_LINGER_MS) == -1 && access(P("wl-rg/latest.bin"), F_OK) != 0 &&
              file_has(P("wl-rg/adapter-status.txt"), "consumer"));
    }
    /* rejected with the component: sent again without it and without the subscription ids */
    mem_open(r, "ident_route_guidance", "yes", 0);
    CHECK(ph_wait_up(&g_ph, 50));
    ph_send_id(&g_ph, IAP2_ID_START_IDENTIFICATION);
    CHECK(ph_wait(&g_ph, IAP2_ID_IDENTIFICATION_INFORMATION, 300));
    {
        uint8_t b[32];
        iap2_wr w;
        iap2_wr_init(&w, b, sizeof b);
        iap2_wr_msg_begin(&w, IAP2_ID_IDENTIFICATION_REJECTED);
        iap2_wr_param_none(&w, 30);
        ph_send(&g_ph, b, iap2_wr_msg_end(&w));
    }
    CHECK(ph_wait_n(&g_ph, IAP2_ID_IDENTIFICATION_INFORMATION, 2, 300));
    i = ph_last(&g_ph, IAP2_ID_IDENTIFICATION_INFORMATION);
    CHECK(i >= 0 && !iap2_ident_parse(g_ph.rmsg[i], g_ph.rlen[i], &idt) && !idt.rg.present && !has_id(idt.sent, idt.n_sent, 0x5200));
    CHECK(file_has(r->logp, "and without the route guidance component"));
    CHECK(ph_happy(&g_ph, 500) && ph_count(&g_ph, 0x5200) == 0); /* nothing for a component that is not declared */
    mem_close(r);
    /* route guidance without send_subscriptions: 0x5200 still follows authentication, no other subscription */
    mem_open(r, "ident_route_guidance", "yes", 0);
    CHECK(!r->c.send_subscriptions && ph_wait_up(&g_ph, 50) && ph_happy(&g_ph, 500));
    i = ph_last(&g_ph, IAP2_ID_IDENTIFICATION_INFORMATION);
    CHECK(i >= 0 && !iap2_ident_parse(g_ph.rmsg[i], g_ph.rlen[i], &idt) && idt.rg.present && has_id(idt.sent, idt.n_sent, 0x5200) &&
          has_id(idt.recv, idt.n_recv, 0x5201) && !has_id(idt.recv, idt.n_recv, 0x5000));
    CHECK(ph_count(&g_ph, 0x5200) == 1 && msg_u16(&g_ph, ph_last(&g_ph, 0x5200), 0, &v) && v == 3);
    CHECK(ph_count(&g_ph, 0x5000) == 0 && ph_count(&g_ph, 0x4154) == 0);
    mem_close(r);
    /* the session link key does not touch Bluetooth: identification byte for byte as without it, no 0x5200 */
    g_mem_transport = WLCP_TR_BT;
    mem_open(r, "ident_route_guidance", "yes", 1);
    CHECK(mem_to_auth_done(r));
    i = ph_last(&g_ph, IAP2_ID_IDENTIFICATION_INFORMATION);
    CHECK(i >= 0 && g_ph.rlen[i] == n_bt && !memcmp(g_ph.rmsg[i], id_bt, n_bt) && ph_count(&g_ph, 0x5200) == 0);
    mem_close(r);
    /* ident_route_guidance_bt: the component and 0x5200 on Bluetooth */
    mem_open(r, "ident_route_guidance_bt", "yes", 1);
    CHECK(mem_to_auth_done(r));
    i = ph_last(&g_ph, IAP2_ID_IDENTIFICATION_INFORMATION);
    CHECK(i >= 0 && !iap2_ident_parse(g_ph.rmsg[i], g_ph.rlen[i], &idt) && idt.rg.present && has_id(idt.sent, idt.n_sent, 0x5200));
    CHECK(ph_count(&g_ph, 0x5200) == 1);
    mem_close(r);
    /* ... and not on the session link */
    g_mem_transport = WLCP_TR_SESSION;
    mem_open(r, "ident_route_guidance_bt", "yes", 0);
    CHECK(ph_wait_up(&g_ph, 50) && ph_happy(&g_ph, 500));
    i = ph_last(&g_ph, IAP2_ID_IDENTIFICATION_INFORMATION);
    CHECK(i >= 0 && g_ph.rlen[i] == n_bt && !memcmp(g_ph.rmsg[i], id_bt, n_bt) && ph_count(&g_ph, 0x5200) == 0);
    mem_close(r);
    /* default off: the identification has no param 30 and no route guidance ids (the bytes the car sends today) */
    {
        wlcp_conf c;
        CHECK(n_bt > 0 && !iap2_ident_parse(id_bt, n_bt, &idt) && !idt.rg.present && !has_id(idt.sent, idt.n_sent, 0x5200));
        tconf(&c, 0);
        CHECK(!c.ident_route_guidance && !c.ident_route_guidance_bt && c.rg_comp_id == 3);
        wlcp_conf_defaults(&c);
        CHECK(c.session_port == 0 && !c.ident_route_guidance && !c.ident_route_guidance_bt && !c.session_start_on_avail && !c.session_link_profile_bt &&
              !strcmp(c.session_state_path, "/ramdisk/wlcp/session-iap2"));
    }
    g_mem_transport = WLCP_TR_BT;
    g_fake_clock = 0;
}

static void test_session_tcp(void)
{
    drig d;
    phone *bt = &g_ph, *se = &g_ph2;
    char b[16];
    unsigned sport = free_port();
    char *lg;
    printf("session link over TCP (next to Bluetooth)\n");
    snprintf(b, sizeof b, "%u", sport);
    unlink(P("session-iap2"));
    CHECK(d_start(&d, "session_port", b, "send_start_session", "yes", SG_FAKE) == 0);
    CHECK(wait_log(d.logp, "listening on session link port", 1000));
    put_file(d.c.gate_file, "1");
    CHECK(mkdir(P("bt-release.wlcpd.new"), 0755) == 0); /* the release request below cannot be written at first */
    put_file(P("bt-release.new"), "airplayd is writing");  /* the other writer's temporary file: never ours to touch */

    /* Bluetooth first, up to the Wi-Fi reply */
    d_phone(&d, bt, 1);
    CHECK(ph_wait_up(bt, 1000) && ph_happy(bt, 1500));
    /* the session link: airplayd connects, we send detect + SYN, the phone answers */
    ph_init(se, 100);
    se->l.zero_ack = 1;
    CHECK(ph_connect(se, sport) == 0);
    CHECK(ph_wait_up(se, 1000));
    CHECK(wait_log(d.logp, "session link: connection #1 accepted: airplayd opened the iAP2 link inside the AirPlay session", 500));
    CHECK(ph_happy(se, 1500) && check_ident_msg(se, &d.c) && check_auth_msgs(se) && check_wifi_msg(se, &d.c));
    CHECK(wait_log(d.logp, "session link: the phone is identified and authenticated on the session link", 500));
    CHECK(file_has(P("session-iap2"), "state=authenticated"));
    /* fallback seen on another receiver: Bluetooth still open 300 ms (test value; 5 s by default) after the session link authenticated ->
       one release request for the bridge library */
    CHECK(wait_log(d.logp, "bt release: request file not written", 1500) && access(P("bt-release"), F_OK) != 0);
    ph_run(se, 2300, NULL, NULL); /* over the next try, 2 s after the first */
    CHECK(count_in(d.logp, "bt release: request file not written") == 1 && access(P("bt-release"), F_OK) != 0);
    rmdir(P("bt-release.wlcpd.new")); /* a failed write is no request: tried again while both links are up */
    CHECK(wait_log(d.logp, "bt release: the Bluetooth iAP2 link is still open 300 ms after the session link authenticated", 3500));
    CHECK(file_has(P("bt-release"), "v=1\nts_ms=") && access(P("bt-release.wlcpd.new"), F_OK) != 0);
    CHECK(file_has(P("bt-release.new"), "airplayd is writing"));
    unlink(P("bt-release.new"));
    unlink(P("bt-release"));
    ph_run(se, 500, NULL, NULL);
    CHECK(access(P("bt-release"), F_OK) != 0); /* once per session connection */
    /* 0x4300 on both: Bluetooth answers with 0x4301, the session link does not */
    ph_send_id(se, 0x4300);
    ph_run(se, 600, NULL, NULL);
    ph_send_id(bt, 0x4300);
    CHECK(ph_wait(bt, 0x4301, 1500));
    ph_run(se, 300, NULL, NULL);
    CHECK(ph_count(se, 0x4301) == 0 && file_has(d.logp, "session link: CarPlayAvailability on the session link"));
    /* the two links run in parallel: both answer a new 0x5702 */
    ph_send_id(bt, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    CHECK(ph_wait_n(bt, IAP2_ID_ACC_WIFI_CONFIG, 2, 1500));
    ph_send_id(se, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    CHECK(ph_wait_n(se, IAP2_ID_ACC_WIFI_CONFIG, 2, 1500));
    /* a new connection replaces the old one on the session port; Bluetooth stays */
    {   /* the old socket stays open on purpose: the daemon closes it */
        int old_fd = se->fd;
        se->fd = -1;
        ph_free(se);
        ph_init(se, 100);
        se->l.zero_ack = 1;
        CHECK(ph_connect(se, sport) == 0);
        CHECK(ph_wait_up(se, 1000));
        CHECK(wait_log(d.logp, "session link: connection closed: replaced by a new connection", 500));
        {
            uint8_t x[256];
            ssize_t n;
            uint32_t end = real_ms() + 1000;
            do
                n = read(old_fd, x, sizeof x);
            while (n > 0 && (int32_t)(end - real_ms()) > 0);
            CHECK(n == 0); /* EOF on the replaced connection */
        }
        close(old_fd);
    }
    CHECK(ph_happy(se, 1500) && ph_count(se, IAP2_ID_IDENTIFICATION_INFORMATION) == 1);
    ph_send_id(bt, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    CHECK(ph_wait_n(bt, IAP2_ID_ACC_WIFI_CONFIG, 3, 1500) && !bt->eof);
    /* airplayd closes (AirPlay session ended): state closed, Bluetooth still answers */
    ph_free(se);
    CHECK(wait_log(d.logp, "session link: connection closed: closed by airplayd (AirPlay session ended)", 1000));
    CHECK(file_has(P("session-iap2"), "state=closed"));
    ph_send_id(bt, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    CHECK(ph_wait_n(bt, IAP2_ID_ACC_WIFI_CONFIG, 4, 1500));
    /* Bluetooth closes, the session link can still come (the phone dropped Bluetooth after disableBluetooth) */
    ph_free(bt);
    CHECK(wait_log(d.logp, "bridge connection closed: closed by the bridge", 1000));
    ph_init(se, 100);
    se->l.zero_ack = 1;
    CHECK(ph_connect(se, sport) == 0 && ph_wait_up(se, 1000) && ph_happy(se, 1500));
    ph_free(se);
    CHECK(stop_daemon(d.pid) == 0);
    lg = slurp(d.logp);
    CHECK(!strstr(lg, TEST_PASS) && !strstr(lg, TEST_SSID) && !strstr(lg, TEST_SERIAL) && !strstr(lg, TEST_BT));
    CHECK(strstr(lg, "session link: phase LINK_SYNC -> IDENT_WAIT") && strstr(lg, "bridge connection #1 accepted"));
    CHECK(!strstr(lg, "session link: bt-phone") && !strstr(lg, "session link: hotspot") && !strstr(lg, "session link: pairing window"));
    free(lg);

    /* V5-11: the cluster's route guidance mailbox through the daemon's loop: written from the first 0x5200, heartbeat while the
       link lives, route state 0 when airplayd closes it, then only latest.bin removed (the consumer's file stays) */
    {
        static mbox mb;
        uint32_t s1, end;
        unlink(P("wl-rg/latest.bin"));
        sport = free_port();
        snprintf(b, sizeof b, "%u", sport);
        CHECK(d_start(&d, "session_port", b, "ident_route_guidance", "yes", SG_FAKE) == 0);
        CHECK(wait_log(d.logp, "listening on session link port", 1000));
        ph_init(se, 100);
        se->l.zero_ack = 1;
        CHECK(ph_connect(se, sport) == 0 && ph_wait_up(se, 1000) && ph_happy(se, 1500) && ph_wait(se, 0x5200, 1000));
        CHECK(wait_log(d.logp, "session link: route guidance mailbox: started (component 3 shown as 16)", 500));
        send_rg_update(se, 0x5202, 3);
        send_rg_update(se, 0x5201, 3);
        ph_run(se, 300, NULL, NULL);
        CHECK(mb_load(P("wl-rg/latest.bin"), &mb) == 0 && mb.seq == 2 && mb.id[0] == 0x5202 && mb_comp(&mb, 0) == 16 && mb_comp(&mb, 1) == 16);
        s1 = mb.serial;
        ph_run(se, 1200, NULL, NULL);
        CHECK(mb_load(P("wl-rg/latest.bin"), &mb) == 0 && mb.seq == 2 && mb.serial >= s1 + 2); /* heartbeat every 500 ms */
        put_file(P("wl-rg/adapter-status.txt"), "consumer\n");
        ph_free(se);
        CHECK(wait_log(d.logp, "session link: route guidance mailbox: session ended (route state 0 written); messages 0x5201 1, 0x5202 1", 1000));
        end = real_ms() + 3000;
        while (access(P("wl-rg/latest.bin"), F_OK) == 0 && (int32_t)(end - real_ms()) > 0)
            msleep(20);
        CHECK(access(P("wl-rg/latest.bin"), F_OK) != 0 && access(P("wl-rg/latest.bin.tmp"), F_OK) != 0 &&
              file_has(P("wl-rg/adapter-status.txt"), "consumer"));
        CHECK(stop_daemon(d.pid) == 0);
        CHECK(file_has(d.logp, "session link: route guidance mailbox: latest.bin removed") && !file_has(d.logp, "Hidden Street") &&
              !file_has(d.logp, "Secret Destination"));
    }
    /* the session port taken by someone else: logged, Bluetooth works */
    {
        struct sockaddr_in sa;
        int one = 1, blk = socket(AF_INET, SOCK_STREAM, 0);
        sport = free_port();
        memset(&sa, 0, sizeof sa);
        sa.sin_family = AF_INET;
        sa.sin_port = htons((unsigned short)sport);
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        setsockopt(blk, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        CHECK(bind(blk, (struct sockaddr *)&sa, sizeof sa) == 0 && listen(blk, 1) == 0);
        snprintf(b, sizeof b, "%u", sport);
        CHECK(d_start(&d, "session_port", b, NULL, NULL, SG_FAKE) == 0);
        CHECK(wait_log(d.logp, "cannot listen on the session link port", 1000));
        d_phone(&d, bt, 1);
        CHECK(ph_wait_up(bt, 1000) && ph_happy(bt, 1500));
        ph_free(bt);
        CHECK(stop_daemon(d.pid) == 0);
        close(blk);
    }
    /* session_port = 0: no second listener */
    CHECK(d_start(&d, NULL, NULL, NULL, NULL, SG_FAKE) == 0);
    CHECK(stop_daemon(d.pid) == 0 && !file_has(d.logp, "session link port") && file_has(d.logp, "config: session link off"));
    {
        wlcp_conf c;
        char err[160];
        tconf(&c, 0);
        SETC(&c, "session_port", "57342");
        CHECK(wlcp_conf_validate(&c, err, sizeof err) == -1 && strstr(err, "session_port must differ"));
        tconf(&c, 0);
        SETC(&c, "ident_route_guidance", "yes");
        SETC(&c, "route_guidance_component_id", "2");
        CHECK(wlcp_conf_validate(&c, err, sizeof err) == -1 && strstr(err, "route_guidance_component_id"));
        CHECK(wlcp_conf_set(&c, "session_link_profile", "usb", err, sizeof err) == -1);
        CHECK(wlcp_conf_set(&c, "session_state_path", "relative/path", err, sizeof err) == -1);
    }
}

int main(int argc, char **argv)
{
    char cmd[300];
    setvbuf(stdout, NULL, _IONBF, 0);
    snprintf(g_dir, sizeof g_dir, "/tmp/wlcpd-test.XXXXXX");
    if (!mkdtemp(g_dir)) {
        printf("mkdtemp failed\n");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    mkdir(P("persist"), 0700);
    mkdir(P("ram"), 0700);
    test_conf();
    test_log();
    test_wifi_rt();
    test_mfi();
    test_phase_memory();
    test_start_observed();
    test_tcp();
    test_secrets();
    test_time_bounds();
    test_close_fds();
    test_uptime_gate();
    test_bt_phone();
    test_session_memory();
    test_session_tcp();
    test_loopback_and_overlay(argc > 1 ? argv[1] : "./wlcpd");
    test_binary(argc > 1 ? argv[1] : "./wlcpd");
    snprintf(cmd, sizeof cmd, "rm -rf %s", g_dir);
    if (system(cmd)) {
    }
    printf("\n%d checks, %d failed\n", g_checks, g_fail);
    printf(g_fail ? "FAILED\n" : "ALL TESTS PASSED\n");
    return g_fail ? 1 : 0;
}
