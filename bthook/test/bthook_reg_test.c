/* SPDX-License-Identifier: GPL-3.0-or-later
 * Host test of the register mode of wlcp_bthook.c (built with -DWLCP_BTHOOK_REGISTER -DWLCP_BTHOOK_TEST). The btstack functions are
 * fakes that record their calls; btstack memory is a buffer. One scenario per process: bthook_reg_test <case> <work dir>.
 * Exit 0 = pass; a failure prints "FAIL: ..." to stderr. run_test.sh drives the cases and sets the marker paths. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

void wlcp_bthook_init(void);
uint32_t wlcp_logcv_impl(uintptr_t ra, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5, uint32_t a6,
                         uint32_t a7, uint32_t a8, uint32_t a9, uint32_t a10, uint32_t a11);
void *wlcp_ctor_impl(void *self, const void *name, uint32_t level, uint32_t flags);
uint32_t wlcp_test_p2u(const void *p);
void *wlcp_test_u2p(uint32_t u);
void wlcp_test_set_port(unsigned p);
void wlcp_test_set_wait(unsigned ms);
extern void (*wlcp_test_pump_hook)(void);
extern void (*wlcp_test_pend_hook)(void);
unsigned wlcp_test_stat(int i);
uint8_t *wlcp_test_chan_mem(void);
uint8_t *wlcp_test_svc_mem(void);
uint8_t *wlcp_test_rec_mem(int i);
uint8_t *wlcp_test_pkt(int i);
int wlcp_test_wakefd(int i);
int wlcp_test_fd(int i);
unsigned wlcp_test_pkt_size(void);
uint8_t *wlcp_test_pool_lo(void);
uint8_t *wlcp_test_pool_hi(void);

typedef struct {
    uint32_t (*reg_server)(void *chan, void *svc, uint32_t credit);
    uint32_t (*dereg_server)(void *chan, void *svc);
    uint32_t (*respond)(void *chan, uint32_t accept);
    uint32_t (*advance_credit)(void *chan, uint32_t n);
    uint32_t (*send_data)(void *chan, void *pkt);
    uint32_t (*frame_size)(void *chan);
    uint32_t (*sdp_add)(void *rec);
    uint32_t (*sdp_remove)(void *rec);
} bt_api;
bt_api wlcp_test_api;
void *wlcp_test_chan;
void *wlcp_test_real_logcv;
void *wlcp_test_real_ctor;
void *wlcp_test_chan_sym;
int wlcp_test_fatal(void);
void *wlcp_test_dlsym(int next, const char *name)
{
    (void)next;
    if (!strcmp(name, "_ZN7tracing7Channel5logCVEsPKcz")) return wlcp_test_real_logcv;
    if (!strcmp(name, "_ZN7tracing7ChannelC1ERKN3ipl12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEsj")) return wlcp_test_real_ctor;
    return NULL;
}
void wlcp_test_set_text_hash(uint64_t h);
/* client open mode (bridge library only) */
typedef struct {
    uint32_t (*sdp_query)(void *tok, uint32_t mode);
    uint32_t (*sdp_parse)(void *tok);
    uint32_t (*rf_open_client)(void *rm, uint32_t server_id, void *chan, uint32_t credit);
    uint32_t (*rf_close)(void *chan);
} bt_capi;
bt_capi wlcp_test_capi;
typedef struct {
    uint32_t (*add)(void *h, void (*cb)(void *h, uint8_t ev, uint16_t status));
    uint32_t (*create)(void *h, const uint8_t *addr);
    uint32_t (*remove)(void *h);
    uint32_t (*del)(void *h);
    void (*lock)(void);
    void (*unlock)(void);
} bt_papi;
bt_papi wlcp_test_papi;
void *wlcp_test_bt_sym;
uint32_t wlcp_test_addr(const void *p);
#ifdef WLCP_BTHOOK_BRIDGE
unsigned wlcp_test_cl(int i);
unsigned wlcp_test_rel(int i);
unsigned wlcp_test_ro(void);
unsigned wlcp_test_latch(void);
unsigned wlcp_test_pg(int i);
uint8_t *wlcp_test_cchan_mem(void);
uint8_t *wlcp_test_tok_mem(void);
#endif

#define BUFN 0x600000u
static uint8_t *g_buf;
static const char *W;
static char P_LOG[256], P_GUARD[256], P_OFF[256], P_KILL1[256], P_CLON[256], P_LAST[256], P_CGUARD[256];
static char P_RELON[256], P_RREQ[256], P_RGUARD[256], P_ROREQ[256], P_RECV[256], P_SESS[256], P_LOCAL[256], P_PGON[256], P_PGUARD[256];

const void *wlcp_test_ptr(uint32_t addr) { return addr + 96 <= BUFN ? g_buf + addr : NULL; }
uint32_t wlcp_test_addr(const void *p) { return p != NULL && (const uint8_t *)p >= g_buf && (const uint8_t *)p < g_buf + BUFN ? (uint32_t)((const uint8_t *)p - g_buf) : 0; }

static void die(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
#include <stdarg.h>
static void die(const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "FAIL: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fprintf(stderr, "\n");
    if (access(P_LOG, R_OK) == 0) { fprintf(stderr, "--- log ---\n"); { char c[300]; snprintf(c, sizeof c, "cat %s >&2", P_LOG); if (system(c)) {} } }
    exit(1);
}
#define CHECK(c) do { if (!(c)) die("%s:%d: %s", __FILE__, __LINE__, #c); } while (0)

static void msleep(unsigned ms) { usleep(ms * 1000u); }

/* the library's mutexes (run_test.sh: -Dpthread_mutex_lock=wlcp_test_lock, ..unlock..): no thread ever takes a second one (a log line or
 * a recursive lock under g_mx) or calls the stack with one held (rec); g_seen_*: g_open / g_pend as the thread finds and leaves them */
#undef pthread_mutex_lock
#undef pthread_mutex_unlock
int pthread_mutex_lock(pthread_mutex_t *m);
int pthread_mutex_unlock(pthread_mutex_t *m);
static __thread int g_held, g_seen_on;
static __thread unsigned g_seen_first, g_seen_last;
int wlcp_test_lock(pthread_mutex_t *m)
{
    int r;
    if (g_held) die("a second mutex taken with one held");
    if (g_seen_on == 1) { g_seen_first = wlcp_test_stat(14); g_seen_on = 2; }
    r = pthread_mutex_lock(m);
    g_held = 1;
    return r;
}
int wlcp_test_unlock(pthread_mutex_t *m)
{
    if (g_seen_on == 2) { g_seen_last = wlcp_test_stat(14); g_seen_on = 3; }
    g_held = 0;
    return pthread_mutex_unlock(m);
}

/* the library's clock (run_test.sh: -Dclock_gettime=wlcp_test_clock): the real one; g_clock_slow_ms holds this thread's next read up */
#undef clock_gettime
int clock_gettime(clockid_t id, struct timespec *ts);
static __thread unsigned g_clock_slow_ms;
int wlcp_test_clock(clockid_t id, struct timespec *ts)
{
    int r = clock_gettime(id, ts);
    if (g_clock_slow_ms) { unsigned ms = g_clock_slow_ms; g_clock_slow_ms = 0; msleep(ms); }
    return r;
}

static __attribute__((unused)) int count_log(const char *s)
{
    FILE *f = fopen(P_LOG, "r");
    char *t, *q;
    long n;
    int r = 0;
    if (!f) return 0;
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    t = calloc(1, (size_t)n + 1);
    if (fread(t, 1, (size_t)n, f) != (size_t)n) {}
    fclose(f);
    for (q = t; (q = strstr(q, s)) != NULL; q += strlen(s)) r++;
    free(t);
    return r;
}
static int log_has(const char *s)
{
    FILE *f = fopen(P_LOG, "r");
    char *t;
    long n;
    int r;
    if (!f) return 0;
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    t = calloc(1, (size_t)n + 1);
    if (fread(t, 1, (size_t)n, f) != (size_t)n) {}
    fclose(f);
    r = strstr(t, s) != NULL;
    free(t);
    return r;
}
static void wait_log(const char *s)
{
    int i;
    for (i = 0; i < 300; i++) { if (log_has(s)) return; msleep(10); }
    die("log line never appeared: %s", s);
}
static void wait_stat(int idx, unsigned v)
{
    int i;
    for (i = 0; i < 400; i++) { if (wlcp_test_stat(idx) >= v) return; msleep(10); }
    die("stat %d never reached %u (is %u)", idx, v, wlcp_test_stat(idx));
}
static int exists(const char *p) { struct stat st; return stat(p, &st) == 0; }
static int __attribute__((unused)) lexists(const char *p) { struct stat st; return lstat(p, &st) == 0; }
static int __attribute__((unused)) is_regular(const char *p) { struct stat st; return lstat(p, &st) == 0 && S_ISREG(st.st_mode); }
/* the library's monotonic ms of the first log line that contains s (0: none) */
static unsigned long long __attribute__((unused)) log_ts(const char *s)
{
    FILE *f = fopen(P_LOG, "r");
    char line[512];
    unsigned long long t = 0;
    if (!f) return 0;
    while (fgets(line, sizeof line, f)) if (strstr(line, s) && line[0] == '[') { t = strtoull(line + 1, NULL, 10); break; }
    fclose(f);
    return t;
}

/* ---- fake btstack ---- */
#define MAXCALL 64
static char g_calls[MAXCALL][48];
static volatile int g_ncalls;
static pthread_mutex_t g_cm = PTHREAD_MUTEX_INITIALIZER;
static void rec(const char *fmt, ...)
{
    va_list ap;
    if (g_held) die("the stack is called with a mutex of the library held");
    pthread_mutex_lock(&g_cm);
    if (g_ncalls < MAXCALL) {
        va_start(ap, fmt);
        vsnprintf(g_calls[g_ncalls], sizeof g_calls[0], fmt, ap);
        va_end(ap);
        g_ncalls++;
    }
    pthread_mutex_unlock(&g_cm);
}
static int calls_eq(int n, ...)       /* exact sequence of recorded call names */
{
    va_list ap;
    int i, ok = g_ncalls == n;
    va_start(ap, n);
    for (i = 0; i < n; i++) { const char *e = va_arg(ap, const char *); if (i < g_ncalls && strcmp(g_calls[i], e) != 0) ok = 0; }
    va_end(ap);
    if (!ok) { for (i = 0; i < g_ncalls; i++) fprintf(stderr, "call %d: %s\n", i, g_calls[i]); }
    return ok;
}
static int count_calls(const char *prefix)
{
    int i, n = 0;
    for (i = 0; i < g_ncalls; i++) if (strncmp(g_calls[i], prefix, strlen(prefix)) == 0) n++;
    return n;
}

static uint32_t rc_reg, rc_dereg, rc_sdp1, rc_sdp2 = 0, rc_send = 2, rc_respond = 2, rc_adv;
static unsigned id_ret = 4;
static unsigned frame = 0x13ab;
static int sdp_n;
static struct { uint8_t num; uint32_t cod; uint8_t ids_ok; unsigned id[8], len[8]; uint8_t val[8][32]; int guard_present; } g_sdp[2];
static int g_guard_during_reg, g_cred_seen, g_cb_seen, g_frame_seen, g_prio_seen, g_svc_zero, g_chan_zero;
static void *g_chan_ptr;
static void *g_send_chan;
static void (*g_cb)(void *, const uint8_t *);
static struct { uint8_t data[2048]; unsigned len, flags_at_send; void *pkt; uint8_t snap[0x80]; int handled; } g_sent[64];
static volatile int g_nsent;

/* What the stack really does to a packet it was given (review F1, binary 0x277210 RF_SendData + 0x20b278 frame builder): the list node
 * (+0, +4) and the owner (+0x14) when it is queued, and in the sender thread headerLen +0x45, the FCS +0x46, the tail pointer +0x18 and
 * tail length +0x1c, flags +0xe, headerLen byte +0x10, and the RFCOMM header bytes at the END of the 0x64 byte BtPacket (address, control,
 * length byte(s) and the credit byte, up to +0x62), then the L2CAP layer prepends four more bytes below them. Nothing outside +0..+0x63. */
static unsigned char g_allowed[0x64];
static void mark(unsigned from, unsigned to) { unsigned i; for (i = from; i < to; i++) g_allowed[i] = 1; }
static void init_allowed(void)
{
    mark(0, 8); mark(0x10, 0x11); mark(0xe, 0x10); mark(0x14, 0x1e); mark(0x45, 0x47); mark(0x5a, 0x63);
}
static void stack_writes(uint8_t *p, unsigned len)
{
    unsigned h = len > 127 ? 4 : 3;                         /* RFCOMM header length: one or two length bytes */
    memset(p, 0xe1, 8);                                      /* Flink, Blink of the queue node */
    memset(p + 0x14, 0xe2, 4);                               /* owner channel */
    memset(p + 0x18, 0xe3, 4);                               /* tail pointer (= pkt + 0x46) */
    p[0x1c] = 1; p[0x1d] = 0;                                /* tail length */
    p[0x45] = (uint8_t)h;
    p[0x46] = 0x77;                                          /* FCS */
    p[0xe] = (uint8_t)((p[0xe] & 1) | 4);
    p[0x10] = 0;
    p[0x62 - h] = 0x11;                                      /* address byte */
    p[0x63 - h] = 0x22;                                      /* control byte */
    p[0x64 - h] = 0x33;                                      /* length byte (low) */
    if (h == 4) p[0x61] = 0x44;                              /* second length byte */
    p[0x62] = 0x55;                                          /* credit byte */
    memset(p + 0x5a, 0xe4, 4);                               /* L2CAP header prepended below the address byte */
}
/* every packet that is in flight (sent, event 6 not yet given): bytes the stack does not own are exactly what the library wrote */
static void check_pool(const char *when)
{
    int i;
    unsigned o, sz = wlcp_test_pkt_size();
    for (o = 0; o < 16; o++) if (wlcp_test_pool_lo()[o] != 0xa5 || wlcp_test_pool_hi()[o] != 0xa5) die("%s: pool guard bytes overwritten", when);
    for (i = 0; i < (int)g_nsent; i++) {
        uint8_t *p = g_sent[i].pkt;
        if (g_sent[i].handled) continue;
        for (o = 0; o < 0x64; o++) if (!g_allowed[o] && p[o] != g_sent[i].snap[o]) die("%s: packet %d byte 0x%x changed by someone else (%02x -> %02x)", when, i, o, g_sent[i].snap[o], p[o]);
        for (o = 0x64; o < sz; o++) if (p[o] != 0) die("%s: packet %d tail byte 0x%x written", when, i, o);
    }
}
static void cb_handled(void *pkt);
static void handle_pkt(int i) { g_sent[i].handled = 1; cb_handled(g_sent[i].pkt); }

static uint32_t f_reg(void *chan, void *svc, uint32_t credit)
{
    uint8_t *c = chan;
    unsigned i;
    rec("reg");
    g_chan_ptr = chan;
    g_guard_during_reg = exists(P_GUARD);
    g_cred_seen = (int)credit;
    g_cb = (void (*)(void *, const uint8_t *))wlcp_test_u2p(c[8] | (c[9] << 8) | (c[10] << 16) | ((uint32_t)c[11] << 24));
    g_cb_seen = g_cb != NULL;
    g_frame_seen = c[0xc] | (c[0xd] << 8);
    g_prio_seen = c[0xe];
    g_svc_zero = ((uint8_t *)svc)[0] == 0;
    g_chan_zero = 1;
    for (i = 0; i < 0x100; i++) if (i < 8 || i > 0xf) if (c[i]) g_chan_zero = 0;
    if (rc_reg == 0) ((uint8_t *)svc)[0] = (uint8_t)id_ret;
    return rc_reg;
}
static uint32_t f_dereg(void *chan, void *svc) { (void)chan; (void)svc; rec("dereg"); return rc_dereg; }
static void (*g_refuse_hook)(void);                   /* called once inside our refusal of an open */
static uint32_t f_respond(void *chan, uint32_t a)
{
    void (*h)(void) = a ? NULL : g_refuse_hook;
    (void)chan;
    rec("respond%u", (unsigned)a);
    if (h) { g_refuse_hook = NULL; h(); }
    return rc_respond;
}
static uint32_t f_adv(void *chan, uint32_t n) { (void)chan; rec("adv%u", (unsigned)n); return rc_adv; }
static uint32_t f_frame(void *chan) { (void)chan; return frame; }
static uint32_t f_send(void *chan, void *pkt)
{
    uint8_t *p = pkt;
    unsigned len = p[0xc] | (p[0xd] << 8);
    uint8_t *d = wlcp_test_u2p(p[8] | (p[9] << 8) | (p[10] << 16) | ((uint32_t)p[11] << 24));
    int n;
    g_send_chan = chan;
    if (!d || len > frame || len == 0) die("send_data: bad packet (len %u frame %u data %p)", len, frame, (void *)d);
    if (p[0x10] != 0) die("send_data: headerLen not 0");
    n = g_nsent;
    if (n >= 64) return 1;
    check_pool("before a send");
    memcpy(g_sent[n].data, d, len);
    g_sent[n].len = len;
    g_sent[n].flags_at_send = p[0xe] | (p[0xf] << 8);
    g_sent[n].pkt = pkt;
    memcpy(g_sent[n].snap, p, wlcp_test_pkt_size() < 0x80 ? wlcp_test_pkt_size() : 0x80);
    g_sent[n].handled = 0;
    rec("send%u", len);
    if (rc_send == 2) stack_writes(p, len);
    g_nsent = n + 1;
    return rc_send;
}
static uint32_t f_sdp_add(void *r)
{
    uint8_t *rc = r;
    unsigned i, k;
    uint8_t *at;
    int idx = sdp_n++;
    rec("sdp_add");
    if (idx > 1) return 0x12;
    g_sdp[idx].num = rc[8];
    g_sdp[idx].cod = rc[0x10] | (rc[0x11] << 8) | (rc[0x12] << 16) | ((uint32_t)rc[0x13] << 24);
    g_sdp[idx].guard_present = exists(P_GUARD);
    at = wlcp_test_u2p(rc[0xc] | (rc[0xd] << 8) | (rc[0xe] << 16) | ((uint32_t)rc[0xf] << 24));
    for (i = 0; i < rc[8] && i < 8; i++) {
        uint8_t *a = at + i * 12;
        uint8_t *v = wlcp_test_u2p(a[4] | (a[5] << 8) | (a[6] << 16) | ((uint32_t)a[7] << 24));
        g_sdp[idx].id[i] = a[0] | (a[1] << 8);
        g_sdp[idx].len[i] = a[2] | (a[3] << 8);
        if (!v || g_sdp[idx].len[i] > 32) die("sdp attr %u bad value/len", i);
        memcpy(g_sdp[idx].val[i], v, g_sdp[idx].len[i]);
        if ((a[8] | a[9]) != 0) die("sdp attr flags not zero");
        if (i > 0 && g_sdp[idx].id[i] <= g_sdp[idx].id[i - 1]) die("attribute ids not ascending");
    }
    (void)k;
    return idx == 0 ? rc_sdp1 : rc_sdp2;
}
static uint32_t f_sdp_remove(void *r)
{
    rec(r == wlcp_test_rec_mem(1) ? "sdp_rm1" : "sdp_rm2");
    return 0;
}

/* ---- fake real logCV / Channel ctor ---- */
static uint32_t g_lc_args[12];
static int g_lc_calls, g_ctor_calls;
static uint32_t fake_logcv(uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5, uint32_t a6, uint32_t a7,
                           uint32_t a8, uint32_t a9, uint32_t a10, uint32_t a11)
{
    uint32_t a[12] = { a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11 };
    memcpy(g_lc_args, a, sizeof a);
    g_lc_calls++;
    return 0x55;
}
static uint8_t g_threshold_chan[0x100] __attribute__((aligned(8)));
static void *fake_ctor(void *self, const void *name, uint32_t level, uint32_t flags)
{
    uint8_t *c = self;
    (void)name; (void)flags;
    g_ctor_calls++;
    memset(c, 0, 0x100);
    c[0x38] = (uint8_t)level; c[0x39] = 0;          /* threshold = level 7 */
    return self;
}
static uint8_t *other_chan(void) { static uint8_t o[0x100] __attribute__((aligned(8))); return o; }
static void call_logcv(uintptr_t ra)
{
    uint32_t r = wlcp_logcv_impl(ra, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12);
    int i;
    CHECK(r == 0x55);
    for (i = 0; i < 12; i++) CHECK(g_lc_args[i] == (uint32_t)i + 1);   /* every word forwarded verbatim */
}

static const uint8_t car[96] = { 0 };
static void fill_identity(void)
{
    static const struct { uint32_t a; const char *n; unsigned len; uint8_t b[48]; } f[] = {
#include "bthook_ids.h"
    };
    static const struct { uint32_t a; const char *n; unsigned len; uint8_t b[48]; } f2[] = {
#include "bthook_ids_reg.h"
    };
    static const struct { uint32_t a; const char *n; unsigned len; uint8_t b[48]; } f3[] = {
#include "bthook_ids_client.h"
    };
    static const struct { uint32_t a; const char *n; unsigned len; uint8_t b[48]; } f4[] = {
#include "bthook_ids_page.h"
    };
    unsigned i;
    memcpy(g_buf + 0x100000, "\x7f" "ELF", 4);
    memcpy(g_buf + 0x2035c0, "\xf0\x4f\x2d\xe9\x00\x50\xd1\xe5", 8);
    for (i = 0; i < sizeof f / sizeof f[0]; i++) memcpy(g_buf + f[i].a, f[i].b, f[i].len);
    for (i = 0; i < sizeof f2 / sizeof f2[0]; i++) memcpy(g_buf + f2[i].a, f2[i].b, f2[i].len);
    for (i = 0; i < sizeof f3 / sizeof f3[0]; i++) memcpy(g_buf + f3[i].a, f3[i].b, f3[i].len);
    for (i = 0; i < sizeof f4 / sizeof f4[0]; i++) memcpy(g_buf + f4[i].a, f4[i].b, f4[i].len);
    (void)car;
    { uint64_t hh = 0xcbf29ce484222325ull; uint32_t k; for (k = 0; k < 0x1b981c; k++) { hh ^= g_buf[0x100000 + k]; hh *= 0x100000001b3ull; } wlcp_test_set_text_hash(hh); }
}

static void ev(uint8_t *p, unsigned e, unsigned reason, unsigned len, uint32_t ptr)
{
    memset(p, 0, 0x10);
    p[0] = (uint8_t)e;
    p[4] = (uint8_t)reason; p[5] = (uint8_t)(reason >> 8);
    p[8] = (uint8_t)len; p[9] = (uint8_t)(len >> 8);
    p[0xc] = (uint8_t)ptr; p[0xd] = (uint8_t)(ptr >> 8); p[0xe] = (uint8_t)(ptr >> 16); p[0xf] = (uint8_t)(ptr >> 24);
}
static void cb(unsigned e, unsigned reason, const void *data, unsigned len, void *pkt)
{
    uint8_t p[0x10];
    ev(p, e, reason, len, data ? wlcp_test_p2u(data) : pkt ? wlcp_test_p2u(pkt) : 0);
    g_cb(g_chan_ptr, p);
}
static void cb_handled(void *pkt) { cb(6, 0, NULL, 0, pkt); }
/* one event whose changes of g_open / g_pend must all lie inside its first locked section */
static __attribute__((unused)) void cb_locked(unsigned e, unsigned before, unsigned after)
{
    CHECK(wlcp_test_stat(14) == before);
    g_seen_on = 1;
    cb(e, 0, NULL, 0, NULL);
    CHECK(g_seen_on == 3 && g_seen_first == before && g_seen_last == after && wlcp_test_stat(14) == after);
    g_seen_on = 0;
}
static volatile int g_hook_ran;
/* in the worker, after it read its clock: an open indication (as from the stack's thread) stamped later than that clock */
static __attribute__((unused)) void late_ind(void)
{
    if (g_hook_ran) return;
    g_hook_ran = 1;
    msleep(5);
    cb(1, 0, NULL, 0, NULL);
}
/* the phone drops the refused request and sends a new one before the worker is done with the refusal; the daemon is there by now */
static unsigned g_again_port;
static void drop_and_ask_again(void)
{
    cb(4, 0, NULL, 0, NULL);
    wlcp_test_set_port(g_again_port);
    cb(1, 0, NULL, 0, NULL);
}
static void reset_hook(void) { if (!g_hook_ran) { g_hook_ran = 1; cb(2, 0, NULL, 0, NULL); } }

/* start the library in the given level (default: 2c, "bridge") */
static const char *g_mode = "bridge";
static void start(void)
{
    setenv("WLCP_BTHOOK", g_mode, 1);
    setenv("LD_PRELOAD", "/lib/x.so", 1);
    wlcp_bthook_init();
}
static void trigger(void) { call_logcv(0x11ed14); }
static void register_all(void)
{
    start();
    trigger();
    wait_log("registered: RFCOMM channel 4");
}

/* ---- local daemon ---- */
static int g_ls = -1, g_cs = -1;
static unsigned listen_on(unsigned port)
{
    struct sockaddr_in sa;
    socklen_t l = sizeof sa;
    int one = 1;
    g_ls = socket(AF_INET, SOCK_STREAM, 0);
    setsockopt(g_ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET; sa.sin_port = htons((uint16_t)port); sa.sin_addr.s_addr = htonl(0x7f000001u);
    if (bind(g_ls, (struct sockaddr *)&sa, sizeof sa) != 0 || listen(g_ls, 1) != 0) die("listen: %s", strerror(errno));
    getsockname(g_ls, (struct sockaddr *)&sa, &l);
    return ntohs(sa.sin_port);
}
static void accept_client(void)
{
    struct pollfd pf = { g_ls, POLLIN, 0 };
    if (poll(&pf, 1, 3000) != 1) die("daemon: no connection from the library");
    g_cs = accept(g_ls, NULL, NULL);
    CHECK(g_cs >= 0);
}
static void cb(unsigned e, unsigned reason, const void *data, unsigned len, void *pkt);
static void wait_call(const char *name)
{
    int i, k;
    for (k = 0; k < 400; k++) { for (i = 0; i < g_ncalls; i++) if (!strcmp(g_calls[i], name)) return; msleep(10); }
    die("call never happened: %s", name);
}
/* the phone connects: open indication, the worker reaches the daemon and accepts, the channel opens (event 2) */
static void open_channel(void)
{
    cb(1, 0, NULL, 0, NULL);
    accept_client();
    wait_call("respond1");
    cb(2, 0, NULL, 0, NULL);
    wait_stat(9, 1);
}
static unsigned read_exact(unsigned n, uint8_t *out, int ms)
{
    unsigned got = 0;
    while (got < n) {
        struct pollfd pf = { g_cs, POLLIN, 0 };
        ssize_t r;
        if (poll(&pf, 1, ms) != 1) break;
        r = read(g_cs, out + got, n - got);
        if (r <= 0) break;
        got += (unsigned)r;
    }
    return got;
}

static const uint8_t X_V1[5][32] = {
    { 0x35, 0x11, 0x1c, 0x00, 0x00, 0x00, 0x00, 0xde, 0xca, 0xfa, 0xde, 0xde, 0xca, 0xde, 0xaf, 0xde, 0xca, 0xca, 0xff },
    { 0x35, 0x0c, 0x35, 0x03, 0x19, 0x01, 0x00, 0x35, 0x05, 0x19, 0x00, 0x03, 0x08, 0x04 },
    { 0x35, 0x03, 0x19, 0x10, 0x02 },
    { 0x35, 0x09, 0x09, 0x65, 0x6e, 0x09, 0x00, 0x6a, 0x09, 0x01, 0x00 },
    { 0x25, 0x0d, 0x57, 0x69, 0x72, 0x65, 0x6c, 0x65, 0x73, 0x73, 0x20, 0x69, 0x41, 0x50, 0x00 } };
static const unsigned X_V1_ID[5] = { 1, 4, 5, 6, 0x100 }, X_V1_LEN[5] = { 19, 14, 5, 11, 15 };
static const uint8_t X_V2[4][32] = {
    { 0x35, 0x11, 0x1c, 0xec, 0x88, 0x43, 0x48, 0xcd, 0x41, 0x40, 0xa2, 0x97, 0x27, 0x57, 0x5d, 0x50, 0xbf, 0x1f, 0xd3 },
    { 0x35, 0x03, 0x19, 0x10, 0x02 },
    { 0x35, 0x09, 0x09, 0x65, 0x6e, 0x09, 0x00, 0x6a, 0x09, 0x01, 0x00 },
    { 0x25, 0x11, 0x57, 0x69, 0x72, 0x65, 0x6c, 0x65, 0x73, 0x73, 0x20, 0x43, 0x61, 0x72, 0x50, 0x6c, 0x61, 0x79, 0x00 } };
static const unsigned X_V2_ID[4] = { 1, 5, 6, 0x100 }, X_V2_LEN[4] = { 19, 5, 11, 19 };

static void check_records(void)
{
    unsigned i;
    CHECK(sdp_n == 2);
    CHECK(g_sdp[0].num == 5 && g_sdp[1].num == 4);
    CHECK(g_sdp[0].cod == 0 && g_sdp[1].cod == 0);
    for (i = 0; i < 5; i++) {
        CHECK(g_sdp[0].id[i] == X_V1_ID[i] && g_sdp[0].len[i] == X_V1_LEN[i]);
        CHECK(memcmp(g_sdp[0].val[i], X_V1[i], X_V1_LEN[i]) == 0);
    }
    CHECK(g_sdp[0].val[1][13] == 4);                  /* RFCOMM channel byte patched with the returned id */
    for (i = 0; i < 4; i++) {
        CHECK(g_sdp[1].id[i] == X_V2_ID[i] && g_sdp[1].len[i] == X_V2_LEN[i]);
        CHECK(memcmp(g_sdp[1].val[i], X_V2[i], X_V2_LEN[i]) == 0);
    }
    CHECK(g_sdp[0].id[0] == 1 && g_sdp[1].id[0] == 1);
    CHECK(g_sdp[0].guard_present && g_sdp[1].guard_present);
}

/* ---- log on persistent flash (bridge library only): rotation at open and at the cap, free-space floor ---- */
#ifdef WLCP_BTHOOK_BRIDGE
#ifdef WLCP_BTHOOK_TEST_FLOORVAR
unsigned long long wlcp_test_floor_kb = 1024;     /* the library's WLCP_BTHOOK_FLOOR_KB in this build */
#endif
static long fsize(const char *p) { struct stat st; return stat(p, &st) == 0 ? (long)st.st_size : -1; }
static int first_byte(const char *p)
{
    unsigned char b = 0;
    int fd = open(p, O_RDONLY), n = fd >= 0 ? (int)read(fd, &b, 1) : -1;
    if (fd >= 0) close(fd);
    return n == 1 ? b : -1;
}
static void fill(const char *p, char ch, int n)
{
    FILE *f = fopen(p, "w");
    int i;
    CHECK(f != NULL);
    for (i = 0; i < n; i++) fputc(ch, f);
    fclose(f);
}
static int log_case(const char *c)
{
    char p1[300];
    snprintf(p1, sizeof p1, "%s.1", P_LOG);
    if (!strcmp(c, "log_keep")) {                 /* default bridge build (cap 32 KB): a file at or below half the cap is appended to */
        fill(P_LOG, 'x', 16384);
        start();
        wait_log("register mode armed");
        CHECK(!exists(p1) && first_byte(P_LOG) == 'x' && fsize(P_LOG) > 16384);
    } else if (!strcmp(c, "log_open")) {          /* above half the cap: moved to .1 (an older .1 replaced), fresh file */
        fill(P_LOG, 'x', 16385);
        fill(p1, 'o', 10);
        start();
        wait_log("register mode armed");
        CHECK(fsize(p1) == 16385 && first_byte(p1) == 'x' && first_byte(P_LOG) == '[' && fsize(P_LOG) < 16384);
    } else if (!strcmp(c, "log_cap")) {           /* cap 1024 build: the line that would pass the cap goes into a fresh file */
        fill(P_LOG, 'x', 500);
        register_all();
        CHECK(calls_eq(3, "reg", "sdp_add", "sdp_add"));
        CHECK(first_byte(p1) == 'x' && fsize(p1) <= 1024 && fsize(p1) > 1024 - 320);
        CHECK(first_byte(P_LOG) == '[' && fsize(P_LOG) > 0 && fsize(P_LOG) <= 1024 && log_has("registered: RFCOMM channel 4"));
#ifdef WLCP_BTHOOK_TEST_FLOORVAR
    } else if (!strcmp(c, "log_floor_run")) {    /* floor reached at the rotation: logging stops, the library keeps working */
        fill(P_LOG, 'x', 500);
        start();
        wait_log("register mode armed");
        wlcp_test_floor_kb = 1ull << 50;
        trigger();
        for (int i = 0; i < 300 && g_ncalls < 3; i++) msleep(10);
        msleep(100);
        CHECK(calls_eq(3, "reg", "sdp_add", "sdp_add") && !exists(P_GUARD) && !exists(P_OFF));
        CHECK(!exists(p1) && first_byte(P_LOG) == 'x' && fsize(P_LOG) <= 1024 && !log_has("registered: RFCOMM channel 4"));
    } else if (!strcmp(c, "log_floor_open") || !strcmp(c, "log_floor_guard")) {
        /* floor reached at start: no log file at all = no action (as when the log cannot be opened); guard marker: bt-off as before */
        wlcp_test_floor_kb = 1ull << 50;
        if (c[10] == 'g') { FILE *f = fopen(P_GUARD, "w"); fclose(f); }
        start();
        CHECK(!exists(P_LOG) && !exists(p1));
        trigger();
        msleep(200);
        CHECK(g_ncalls == 0 && wlcp_test_stat(10) == 0 && wlcp_test_stat(11) == 0);
        CHECK(c[10] == 'g' ? exists(P_OFF) : !exists(P_OFF));
#endif
    } else return 1;
    return 0;
}
#endif

/* ---- client open mode: fake btstack functions, remote device table, cases (bridge library) ---- */
#ifdef WLCP_BTHOOK_BRIDGE
#define RDEV_TAB 0x2d5c74u
static uint32_t rc_sdpq = 2, rc_parse = 0, rc_rfopen = 2;
/* The fakes answer as the binary does (README "Client open"): SDP_Query 1 while the token is queued / in flight (0x1d0db8); RF_OpenClientChannel
 * 5 when the object is already linked (0x27789c), 2 = linked, pending (channel state 6, 0x277908); RF_CloseChannel 2 for an open channel
 * (state 2 -> 4, event 4 follows), 0x13 while disconnecting (state 4), 1 for a pending open (state 6) or an unlinked object (0x2774ac),
 * 0x12 only for out-of-range indices (force_close_12). */
static volatile int g_tok_queued;                   /* fake stack: our token is on its list / in flight */
static volatile int g_fstate;                       /* fake stack: state of our client channel: 0 not linked, 6 open pending, 2 open, 4 disconnecting */
static int force_close_12;
static unsigned g_sdp_ch = 7;
static uint8_t *g_tok_seen;
static void *g_cchan_seen;
static int g_cguard_at_query, g_tok_ok, g_cchan_ok, g_rm_ok;
static uint32_t g_expect_rm;
static const uint8_t X_CQ[26] = { 0x35, 0x11, 0x1c, 0x00, 0x00, 0x00, 0x00, 0xde, 0xca, 0xfa, 0xde, 0xde, 0xca, 0xde, 0xaf, 0xde, 0xca, 0xca, 0xfe,
                                  0x00, 0x64, 0x35, 0x03, 0x09, 0x00, 0x04 };
static uint32_t u32at(const uint8_t *p, unsigned o) { return p[o] | (p[o + 1] << 8) | (p[o + 2] << 16) | ((uint32_t)p[o + 3] << 24); }
static uint32_t f_sdpq(void *tok, uint32_t mode)
{
    uint8_t *t = tok;
    const uint8_t *parms = wlcp_test_u2p(u32at(t, 0x10));
    rec("sdp_query%u", (unsigned)mode);
    if (g_tok_queued) return 1;                     /* the real stack: token already on the list (0x1d0db8) */
    g_tok_seen = t;
    g_cguard_at_query = exists(P_CGUARD);
    g_rm_ok = wlcp_test_addr(wlcp_test_u2p(u32at(t, 8))) == g_expect_rm;
    g_tok_ok = t[0xc] == 6 && (t[0x14] | t[0x15] << 8) == 26 && parms != NULL && memcmp(parms, X_CQ, 26) == 0 && wlcp_test_u2p(u32at(t, 0x18)) != NULL &&
               (t[0x36] | t[0x37] << 8) == 4 && t[0x3a] == 0;
    if (rc_sdpq == 2) g_tok_queued = 1;
    return rc_sdpq;
}
static uint8_t g_chbyte;
static void (*g_parse_hook)(void);
static uint32_t f_parse(void *tok)
{
    uint8_t *t = tok;
    rec("sdp_parse");
    if (g_parse_hook) g_parse_hook();
    if ((t[0x36] | t[0x37] << 8) != 4 || (t[0x38] | t[0x39] << 8) != 3 || t[0x3a] != 0) die("SDP_ParseAttributes: attribute 4 / UUID 3 / mode 0 not set");
    if (rc_parse == 0) {
        g_chbyte = (uint8_t)g_sdp_ch;
        memset(t + 0x3c, 0, 12);
        t[0x3c] = 1; t[0x40] = 1;
        { uint32_t h = wlcp_test_p2u(&g_chbyte); memcpy(t + 0x44, &h, 4); }
    }
    return rc_parse;
}
static uint32_t f_rfopen(void *rm, uint32_t sid, void *chan, uint32_t credit)
{
    uint8_t *c = chan;
    rec("rf_open%u", (unsigned)sid);
    if (g_fstate != 0) return 5;                    /* the real stack: object already in the mux's channel list */
    g_cchan_seen = chan;
    g_cchan_ok = wlcp_test_addr(rm) == g_expect_rm && credit == 7 && wlcp_test_u2p(u32at(c, 8)) != NULL && (c[0xc] | c[0xd] << 8) == 0x13ab && c[0xe] == 0 &&
                 chan != g_chan_ptr;
    if (rc_rfopen == 2) g_fstate = 6;
    return rc_rfopen;
}
static uint32_t rc_srvclose = 2;                    /* RF_CloseChannel on the server channel (BT release) */
static int g_rguard_at_close = -1, g_rguard_at_cclose = -1;
static unsigned g_close_ms;                         /* how long RF_CloseChannel takes */
static uint32_t f_rfclose(void *chan)
{
    if (g_close_ms) msleep(g_close_ms);
    if (chan == g_chan_ptr) {                       /* the registered server channel: only the BT release closes it */
        rec("rf_close_srv");
        g_rguard_at_close = exists(P_RGUARD);
        return rc_srvclose;
    }
    g_rguard_at_cclose = exists(P_RGUARD);
    rec(chan == g_cchan_seen ? "rf_close" : "rf_close_OTHER");
    if (force_close_12) { force_close_12 = 0; return 0x12; }
    if (g_fstate == 2) { g_fstate = 4; return 2; }
    if (g_fstate == 4) return 0x13;
    return 1;                                       /* pending open (6) or not linked (0) */
}

static void phone(unsigned slot, unsigned state, const uint8_t *addr)
{
    uint8_t *e = g_buf + RDEV_TAB + slot * 0x234u;
    if (addr) memcpy(e + 0x13, addr, 6);
    e[0xc] = 1;
    e[0x26] = (uint8_t)state;
}
static const uint8_t PH_A[6] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 }, PH_B[6] = { 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6 };
static void write_last(const uint8_t *a)
{
    FILE *f = fopen(P_LAST, "w");
    int i;
    for (i = 0; i < 6; i++) fprintf(f, "%02X", a[i]);
    fprintf(f, "\n");
    fclose(f);
}
static void touch(const char *p) { FILE *f = fopen(p, "w"); if (f) fclose(f); }
static void sdp_answer(unsigned type)
{
    uint8_t ev[16];
    void (*scb)(const uint8_t *);
    uint32_t h = wlcp_test_p2u(g_tok_seen);
    memset(ev, 0, sizeof ev);
    ev[0] = (uint8_t)type;
    memcpy(ev + 8, &h, 4);
    scb = (void (*)(const uint8_t *))wlcp_test_u2p(u32at(g_tok_seen, 0x18));
    g_tok_queued = 0;
    scb(ev);
}
static void ccb(unsigned e, unsigned reason, const void *data, unsigned len, void *pkt)
{
    uint8_t p[0x10];
    ev(p, e, reason, len, data ? wlcp_test_p2u(data) : pkt ? wlcp_test_p2u(pkt) : 0);
    if (e == 2) g_fstate = 2;
    if (e == 4) g_fstate = 0;
    g_cb(g_cchan_seen, p);
}
static void parse_ind(void) { g_parse_hook = NULL; cb(1, 0, NULL, 0, NULL); }
static void srv_cb_rm(unsigned e, unsigned slot)      /* server channel event 1..4 with the mux's remote device at +0xc */
{
    uint8_t p[0x10];
    ev(p, e, 0, 0x4c, wlcp_test_p2u(g_buf + RDEV_TAB + slot * 0x234u));
    g_cb(g_chan_ptr, p);
}
static void wait_ncalls(const char *prefix, int n)
{
    int k;
    for (k = 0; k < 400; k++) { if (count_calls(prefix) >= n) return; msleep(10); }
    die("call %s never reached %d (is %d)", prefix, n, count_calls(prefix));
}
static int client_calls(void) { return count_calls("sdp_query") + count_calls("sdp_parse") + count_calls("rf_open") + count_calls("rf_close"); }
/* phone link up -> SDP_Query (after the delay), daemon connection accepted */
static void client_to_query(unsigned port_ok)
{
    (void)port_ok;
    wait_call("sdp_query0");
    CHECK(g_tok_ok && g_rm_ok && g_cguard_at_query);
}

static int client_case(const char *c)
{
    int i;
    unsigned port = listen_on(0);
    wlcp_test_set_port(port);
    g_expect_rm = RDEV_TAB + 0x234u;                  /* the phone sits in device entry 1 */
    if (!strcmp(c, "client_off")) {                   /* no BT_CLIENT_ON: one line, then exactly the bridge of today: no client call, nothing learned */
        uint8_t d[10] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 }, got[10];
        unlink(P_CLON);
        phone(1, 3, PH_A);
        register_all();
        CHECK(log_has("client open mode off (no ") && !log_has("client open mode ON"));
        msleep(700);                                  /* well past the delay of the client mode */
        CHECK(client_calls() == 0 && !exists(P_CGUARD) && !exists(P_LAST));
        cb(1, 0, NULL, 0, NULL);
        accept_client();
        wait_call("respond1");
        srv_cb_rm(2, 1);
        wait_stat(9, 1);
        cb(5, 0, d, 10, NULL);
        CHECK(read_exact(10, got, 2000) == 10 && memcmp(got, d, 10) == 0);
        msleep(300);
        CHECK(client_calls() == 0 && !exists(P_LAST) && !log_has("client:"));
        CHECK(wlcp_test_cl(1) == 0 && wlcp_test_cl(0) == 0);
        return 0;
    }
    touch(P_CLON);
    if (!strcmp(c, "client_learn")) {                 /* the phone opens its own channel: stored as the last phone (0600, never in the log) */
        struct stat st;
        char t[32] = { 0 };
        FILE *f;
        phone(1, 3, PH_A);
        register_all();
        CHECK(log_has("client open mode ON") && log_has("no last iAP2 phone yet"));
        srv_cb_rm(1, 1);
        accept_client();
        wait_call("respond1");
        srv_cb_rm(2, 1);
        wait_log("stored as the last iAP2 phone");
        CHECK(stat(P_LAST, &st) == 0 && (st.st_mode & 0777) == 0600);
        f = fopen(P_LAST, "r"); CHECK(f && fgets(t, sizeof t, f)); fclose(f);
        CHECK(!strcmp(t, "112233445566\n"));
        CHECK(!log_has("112233445566") && !log_has("11:22:33") && !log_has("66:55:44"));
        msleep(700);
        CHECK(client_calls() == 0);                   /* the phone opened its own: nothing of ours in this link-up */
        cb(4, 0, NULL, 0, NULL);                      /* the phone closes; its link stays: still nothing of ours */
        msleep(700);
        CHECK(client_calls() == 0);
        return 0;
    }
    if (!strcmp(c, "client_first_pair")) {           /* issue #11: no last phone, one connected device: our channel to it, then stored */
        uint8_t d[10] = { 9, 8, 7, 6, 5, 4, 3, 2, 1, 0 }, got[10];
        char t[32] = { 0 };
        FILE *f;
        register_all();
        CHECK(log_has("no last iAP2 phone yet"));
        phone(1, 3, PH_A);
        wait_log("tried as the first iAP2 phone");
        CHECK(!exists(P_LAST));
        client_to_query(1);
        accept_client();
        sdp_answer(0x46);
        wait_call("rf_open7");
        CHECK(!exists(P_LAST));                       /* not before the channel is open */
        ccb(2, 0, NULL, 0, NULL);
        wait_log("accepted our iAP2 channel: stored as the last iAP2 phone");
        f = fopen(P_LAST, "r"); CHECK(f && fgets(t, sizeof t, f)); fclose(f);
        CHECK(!strcmp(t, "112233445566\n"));
        CHECK(!log_has("112233445566") && !log_has("no last iAP2 phone known yet: waiting"));
        ccb(5, 0, d, 10, NULL);
        CHECK(read_exact(10, got, 2000) == 10 && memcmp(got, d, 10) == 0);
        return 0;
    }
    if (!strcmp(c, "client_first_noservice")) {      /* the only device has no iAP2 service: rejected until btstack restarts, nothing stored */
        rc_parse = 1;
        register_all();
        phone(1, 3, PH_A);
        client_to_query(1);
        accept_client();
        sdp_answer(0x46);
        wait_log("no longer tried as the first iAP2 phone: it has no iAP2 service (not tried again until btstack restarts)");
        phone(1, 0, NULL);
        msleep(200);
        phone(1, 3, PH_A);                            /* the same device again: not tried */
        msleep(900);
        CHECK(count_calls("sdp_query") == 1 && !exists(P_LAST));
        return 0;
    }
    if (!strcmp(c, "client_first_two")) {            /* two connected devices and no last phone: none is guessed */
        register_all();
        phone(1, 3, PH_A);
        phone(2, 3, PH_B);
        msleep(900);
        CHECK(client_calls() == 0 && !log_has("tried as the first iAP2 phone") && !exists(P_LAST));
        phone(2, 0, NULL);                            /* one leaves: the other is tried */
        wait_log("tried as the first iAP2 phone");
        client_to_query(1);
        accept_client();
        return 0;
    }
    if (!strcmp(c, "client_first_down")) {           /* the candidate's link goes down before anything opened: dropped, not stored */
        register_all();
        phone(1, 3, PH_A);
        wait_log("tried as the first iAP2 phone");
        phone(1, 0, NULL);
        wait_log("is no longer tried as the first iAP2 phone: its link is down");
        CHECK(!exists(P_LAST) && wlcp_test_cl(6) == 0);
        phone(1, 3, PH_A);                            /* back: tried again */
        client_to_query(1);
        accept_client();
        return 0;
    }
    if (!strcmp(c, "client_first_race")) {           /* review F1: the candidate's link goes during its SDP query and another device comes: no
                                                        open to anyone with the old answer, the new device is chosen only after the attempt ended */
        register_all();
        phone(1, 3, PH_A);
        client_to_query(1);
        accept_client();
        phone(1, 0, NULL);
        wait_log("is no longer tried as the first iAP2 phone: its link is down");
        phone(2, 3, PH_B);
        msleep(400);
        CHECK(count_log("is the only connected device: tried") == 1);   /* not while our attempt runs */
        sdp_answer(0x46);
        wait_log("the phone's link is gone");
        g_expect_rm = RDEV_TAB + 2u * 0x234u;
        wait_ncalls("sdp_query", 2);                  /* now the new device, after the retry gap */
        CHECK(count_calls("rf_open") == 0 && count_log("is the only connected device: tried") == 2 && g_rm_ok && !exists(P_LAST));
        accept_client();
        return 0;
    }
    if (!strcmp(c, "client_first_headset")) {        /* review F2: a rejected device stays connected; a new phone is still tried */
        rc_parse = 1;
        register_all();
        g_expect_rm = RDEV_TAB + 2u * 0x234u;
        phone(2, 3, PH_B);                            /* a headset, connected for good */
        client_to_query(1);
        accept_client();
        sdp_answer(0x46);
        wait_log("it has no iAP2 service (not tried again until btstack restarts)");
        g_expect_rm = RDEV_TAB + 0x234u;
        phone(1, 3, PH_A);                            /* the new phone */
        wait_ncalls("sdp_query", 2);
        CHECK(g_rm_ok && count_log("is the only connected device: tried") == 2);
        accept_client();
        return 0;
    }
    if (!strcmp(c, "client_first_other_opens")) {    /* the candidate is being tried and another phone opens its own channel: that one is stored */
        char t[32] = { 0 };
        FILE *f;
        register_all();
        phone(1, 3, PH_A);
        client_to_query(1);
        accept_client();
        close(g_cs); g_cs = -1;
        phone(2, 3, PH_B);
        srv_cb_rm(1, 2);
        accept_client();
        wait_call("respond1");
        srv_cb_rm(2, 2);
        wait_log("stored as the last iAP2 phone");
        f = fopen(P_LAST, "r"); CHECK(f && fgets(t, sizeof t, f)); fclose(f);
        CHECK(!strcmp(t, "A1A2A3A4A5A6\n") || !strcmp(t, "a1a2a3a4a5a6\n"));
        sdp_answer(0x46);
        msleep(300);
        CHECK(count_calls("rf_open") == 0);
        return 0;
    }
    write_last(PH_A);
    if (!strcmp(c, "client_identity") || !strcmp(c, "client_btsym") || !strcmp(c, "client_guard_left")) {
        if (!strcmp(c, "client_identity")) g_buf[0x2774dc + 5] ^= 1;     /* RF_OpenClientChannel; the text hash also differs then: ... */
        if (!strcmp(c, "client_btsym")) wlcp_test_bt_sym = g_buf + 0x2d5918;
        if (!strcmp(c, "client_guard_left")) touch(P_CGUARD);
        if (!strcmp(c, "client_identity")) {          /* ... so the worker refuses everything: only the client line is looked at here */
            start();
            CHECK(log_has("client open mode off: identity mismatch at 0x2774dc (RF_OpenClientChannel)"));
            CHECK(!log_has("client open mode ON") && wlcp_test_cl(1) == 0);
            return 0;
        }
        phone(1, 3, PH_A);
        register_all();                               /* the bridge itself is unaffected */
        CHECK(log_has(!strcmp(c, "client_btsym") ? "client open mode off: identity mismatch (the stack context bt" : "client open mode off: marker"));
        msleep(700);
        CHECK(client_calls() == 0 && wlcp_test_cl(1) == 0);
        return 0;
    }
    if (!strcmp(c, "client_happy")) {                 /* link up -> 4 s -> SDP -> open -> bridge, both directions on OUR channel */
        uint8_t d[10] = { 9, 8, 7, 6, 5, 4, 3, 2, 1, 0 }, got[10], pat[30];
        register_all();
        CHECK(log_has("client open mode ON") && log_has("last iAP2 phone #"));
        CHECK(!log_has("112233445566"));
        phone(1, 3, PH_A);
        wait_log("link of the last iAP2 phone #");
        msleep(150);
        CHECK(count_calls("sdp_query") == 0);         /* not before the delay */
        client_to_query(1);
        accept_client();                              /* the daemon connection was made before the query */
        CHECK(wlcp_test_cl(0) == 1 && wlcp_test_cl(7) == 1);
        sdp_answer(0x46);
        wait_call("rf_open7");
        CHECK(g_cchan_ok);
        CHECK(calls_eq(6, "reg", "sdp_add", "sdp_add", "sdp_query0", "sdp_parse", "rf_open7"));
        ccb(2, 0, NULL, 0, NULL);
        wait_log("our channel to phone #");
        CHECK(wlcp_test_stat(8) == 1 && wlcp_test_cl(0) == 4 && !exists(P_CGUARD));
        for (i = 0; i < 3; i++) ccb(5, 0, d, 10, NULL);
        CHECK(count_calls("adv1") == 3);
        CHECK(read_exact(10, got, 2000) == 10 && memcmp(got, d, 10) == 0);
        CHECK(read_exact(20, got, 2000) >= 10);
        memset(pat, 0x5a, sizeof pat);
        CHECK(write(g_cs, pat, 30) == 30);
        wait_stat(4, 1);
        CHECK(g_send_chan == g_cchan_seen);           /* daemon -> phone goes over our channel */
        cb(1, 0, NULL, 0, NULL);                      /* the phone's own indication while ours is open: refused (one channel at a time) */
        CHECK(count_calls("respond0") == 1);
        ccb(4, 19, NULL, 0, NULL);                    /* our channel closes: socket closed, no new attempt in this link-up */
        { char x; CHECK(read_exact(1, (uint8_t *)&x, 2000) == 0); }
        msleep(700);
        CHECK(count_calls("sdp_query") == 1 && wlcp_test_stat(8) == 0);
        phone(1, 0, NULL);                            /* link down, up again: a new attempt */
        wait_log("is down");
        phone(1, 3, PH_A);
        wait_ncalls("sdp_query", 2);
        return 0;
    }
    if (!strcmp(c, "client_phone_first")) {           /* the phone opens its own within the delay: no attempt of ours at all */
        register_all();
        phone(1, 3, PH_A);
        wait_log("link of the last iAP2 phone #");
        srv_cb_rm(1, 1);
        accept_client();
        wait_call("respond1");
        srv_cb_rm(2, 1);
        msleep(800);
        CHECK(client_calls() == 0);
        CHECK(log_has("it is the stored last phone"));
        return 0;
    }
    if (!strcmp(c, "client_wins_sdp")) {              /* the phone's indication during our SDP query: the phone wins, the late answer is ignored */
        register_all();
        phone(1, 3, PH_A);
        client_to_query(1);
        accept_client();
        close(g_cs); g_cs = -1;
        cb(1, 0, NULL, 0, NULL);
        accept_client();                              /* a fresh daemon connection for the phone */
        wait_call("respond1");
        wait_log("the phone wins");
        sdp_answer(0x46);
        wait_log("late SDP answer");
        msleep(300);
        CHECK(count_calls("rf_open") == 0 && count_calls("sdp_parse") == 0 && !exists(P_CGUARD));
        cb(2, 0, NULL, 0, NULL);
        CHECK(wlcp_test_stat(8) == 1);
        msleep(700);
        CHECK(count_calls("sdp_query") == 1);
        return 0;
    }
    if (!strcmp(c, "client_wins_open")) {             /* the phone's indication while our open is pending: ours is closed, and closed again if it opens anyway */
        register_all();
        phone(1, 3, PH_A);
        client_to_query(1);
        accept_client();
        sdp_answer(0x46);
        wait_call("rf_open7");
        close(g_cs); g_cs = -1;
        cb(1, 0, NULL, 0, NULL);
        accept_client();
        wait_call("respond1");
        wait_call("rf_close");                        /* pending open: the stack answers 1 and starts nothing */
        wait_log("the stack started no close");
        CHECK(wlcp_test_cl(0) == 5);                  /* CLOSING: waits for the stack's event */
        ccb(2, 0, NULL, 0, NULL);                     /* ours opens anyway: must go */
        wait_ncalls("rf_close", 2);
        CHECK(g_fstate == 4 && wlcp_test_stat(8) == 0);   /* disconnect started, not bridged */
        ccb(4, 0, NULL, 0, NULL);
        cb(2, 0, NULL, 0, NULL);                      /* the phone's channel opens: bridged */
        CHECK(wlcp_test_stat(8) == 1);
        msleep(100);
        CHECK(wlcp_test_cl(0) == 0 && count_calls("sdp_query") == 1);
        return 0;
    }
    if (!strcmp(c, "client_retry")) {                 /* SDP failed (0x48) three times: 3 attempts, 5 s apart, then none in this link-up */
        register_all();
        phone(1, 3, PH_A);
        for (i = 1; i <= 3; i++) {
            wait_ncalls("sdp_query", i);
            accept_client();
            sdp_answer(0x48);
            wait_stat(9, 0);
            if (i < 3) { msleep(100); CHECK(count_calls("sdp_query") == i); }     /* not before the retry time */
            close(g_cs); g_cs = -1;
        }
        wait_log("3 attempts failed");
        msleep(800);
        CHECK(count_calls("sdp_query") == 3 && count_calls("rf_open") == 0 && !exists(P_CGUARD));
        return 0;
    }
    if (!strcmp(c, "client_noservice")) {             /* the phone has no iAP2 service: blocked for 30 s (here 1.5 s), not just 5 s */
        rc_parse = 1;
        register_all();
        phone(1, 3, PH_A);
        client_to_query(1);
        accept_client();
        sdp_answer(0x46);
        wait_log("no iAP2 service");
        msleep(800);
        CHECK(count_calls("sdp_query") == 1);
        wait_ncalls("sdp_query", 2);
        CHECK(count_calls("rf_open") == 0);
        return 0;
    }
    if (!strcmp(c, "client_sdp_timeout")) {           /* no SDP answer: given up after the limit, token kept until the stack answers */
        register_all();
        phone(1, 3, PH_A);
        client_to_query(1);
        accept_client();
        wait_log("no SDP answer within the time limit");
        msleep(600);
        CHECK(count_calls("sdp_query") == 1 && wlcp_test_cl(0) == 6);     /* CL_STALE: no new query on a token the stack still holds */
        sdp_answer(0x48);
        wait_log("token free again");
        wait_ncalls("sdp_query", 2);
        return 0;
    }
    if (!strcmp(c, "client_open_timeout")) {          /* the open never completes: RF_CloseChannel, wait for event 4, then the next attempt */
        g_close_ms = 5;                               /* the close is stamped later than the worker step's own clock */
        register_all();
        phone(1, 3, PH_A);
        client_to_query(1);
        accept_client();
        sdp_answer(0x46);
        wait_call("rf_open7");
        wait_call("rf_close");
        wait_log("the open did not complete");
        msleep(500);
        CHECK(count_calls("sdp_query") == 1 && wlcp_test_cl(0) == 5);     /* CL_CLOSING: the close of a pending open answers 1, we wait */
        CHECK(log_has("RF_CloseChannel (open timeout) rc=1"));
        CHECK(!log_has("our channel has not closed"));    /* that line is for 60 s without the close event */
        ccb(2, 0, NULL, 0, NULL);                     /* the stack completes the open after all: closed again, never bridged */
        wait_ncalls("rf_close", 2);
        CHECK(wlcp_test_stat(8) == 0 && g_fstate == 4);
        msleep(300);
        CHECK(count_calls("sdp_query") == 1);
        ccb(4, 0, NULL, 0, NULL);
        wait_ncalls("sdp_query", 2);
        return 0;
    }
    if (!strcmp(c, "client_pend_order")) {            /* the worker runs while the stack's thread is still inside the indication */
        register_all();
        g_clock_slow_ms = 300;                        /* several worker rounds (50 ms) while the indication reads the clock */
        cb(1, 0, NULL, 0, NULL);
        accept_client();
        wait_call("respond1");
        msleep(200);
        CHECK(!log_has("connection forgotten"));      /* an unset time must not look like an indication of 30 s ago */
        cb(2, 0, NULL, 0, NULL);
        wait_stat(9, 1);
        return 0;
    }
    if (!strcmp(c, "client_pend_late")) {             /* the indication comes between the worker's clock and its look at the pending open */
        register_all();
        wlcp_test_pend_hook = late_ind;
        accept_client();
        wait_call("respond1");
        msleep(200);
        CHECK(g_hook_ran && !log_has("connection forgotten"));
        cb(2, 0, NULL, 0, NULL);
        wait_stat(9, 1);
        return 0;
    }
    if (!strcmp(c, "client_open_fail")) {             /* the phone refuses our open (event 4 before 2): failed attempt, retry */
        register_all();
        phone(1, 3, PH_A);
        client_to_query(1);
        accept_client();
        sdp_answer(0x46);
        wait_call("rf_open7");
        ccb(4, 7, NULL, 0, NULL);
        wait_log("closed before it opened (reason 7)");
        wait_ncalls("sdp_query", 2);
        return 0;
    }
    if (!strcmp(c, "client_open_rc")) {               /* RF_OpenClientChannel 0x13 / 1 / 0xc (nothing linked): no close, 3 attempts as for any failure */
        static const uint32_t codes[3] = { 0x13, 1, 0xc };
        register_all();
        phone(1, 3, PH_A);
        for (i = 1; i <= 3; i++) {
            rc_rfopen = codes[i - 1];
            wait_ncalls("sdp_query", i);
            accept_client();
            sdp_answer(0x46);
            wait_ncalls("rf_open7", i);
            wait_stat(9, 0);
            close(g_cs); g_cs = -1;
        }
        wait_log("3 attempts failed");
        msleep(300);
        CHECK(count_calls("rf_close") == 0 && wlcp_test_cl(0) == 0 && !log_has("client mode stops") && log_has("nothing linked"));
        return 0;
    }
    if (!strcmp(c, "client_open_linked")) {          /* RF_OpenClientChannel 5 (object already linked): the mode stops, the object is left alone */
        register_all();
        phone(1, 3, PH_A);
        client_to_query(1);
        accept_client();
        g_fstate = 2;                                 /* the fake stack still holds our object */
        sdp_answer(0x46);
        wait_call("rf_open7");
        wait_log("client mode stops");
        msleep(500);
        CHECK(wlcp_test_cl(0) == 7 && count_calls("rf_close") == 0 && count_calls("sdp_query") == 1);
        return 0;
    }
    if (!strcmp(c, "client_dead_close")) {            /* stopped (close answered 0x12) while our open was pending: a late event 2 is still closed */
        register_all();
        phone(1, 3, PH_A);
        client_to_query(1);
        accept_client();
        sdp_answer(0x46);
        wait_call("rf_open7");
        force_close_12 = 1;
        wait_log("invariant violated");
        CHECK(wlcp_test_cl(0) == 7);
        ccb(2, 0, NULL, 0, NULL);
        wait_ncalls("rf_close", 2);
        CHECK(g_fstate == 4 && wlcp_test_stat(8) == 0);
        msleep(300);
        CHECK(count_calls("rf_close") == 2 && count_calls("sdp_query") == 1);
        return 0;
    }
    if (!strcmp(c, "client_cont")) {                  /* answer with a continuation state: logged as such, failed attempt, retry */
        rc_parse = 0x18;
        register_all();
        phone(1, 3, PH_A);
        client_to_query(1);
        accept_client();
        sdp_answer(0x46);
        wait_log("answer in several parts (continuation, not followed up)");
        wait_log("SDP answer in several parts");
        close(g_cs); g_cs = -1;
        wait_ncalls("sdp_query", 2);
        CHECK(count_calls("rf_open") == 0);
        return 0;
    }
    if (!strcmp(c, "client_ind_in_parse")) {          /* the phone's indication arrives while the SDP answer is being parsed: no open of ours */
        register_all();
        phone(1, 3, PH_A);
        client_to_query(1);
        accept_client();
        close(g_cs); g_cs = -1;
        g_parse_hook = parse_ind;
        sdp_answer(0x46);
        accept_client();
        wait_call("respond1");
        msleep(400);
        CHECK(count_calls("rf_open") == 0 && wlcp_test_cl(5) == 0 && wlcp_test_cl(0) == 0);
        return 0;
    }
    if (!strcmp(c, "client_rc")) {                    /* SDP_Query 0x12: token free, retry; then 1 (token queued per the stack): client mode stops */
        rc_sdpq = 0x12;
        register_all();
        phone(1, 3, PH_A);
        wait_ncalls("sdp_query", 1);
        accept_client();
        wait_log("SDP_Query refused the query");
        close(g_cs); g_cs = -1;
        rc_sdpq = 2;
        g_tok_queued = 1;                             /* the stack says: this token is already queued (1, 0x1d0db8) */
        wait_ncalls("sdp_query", 2);
        accept_client();
        wait_log("client mode stops");
        msleep(800);
        CHECK(count_calls("sdp_query") == 2 && wlcp_test_cl(0) == 7);
        return 0;
    }
    if (!strcmp(c, "client_defer")) {                 /* another link being set up: no attempt until it is done (serialized) */
        register_all();
        phone(2, 1, PH_B);
        phone(1, 3, PH_A);
        wait_log("attempt deferred");
        msleep(500);
        CHECK(count_calls("sdp_query") == 0);
        phone(2, 3, PH_B);
        wait_ncalls("sdp_query", 1);
        return 0;
    }
    if (!strcmp(c, "client_other_phone")) {           /* issue #11: the stored phone is away, another phone is the only connected device: it is
                                                         tried and stored; later the stored-before phone alone is tried again and stored back */
        char t[32] = { 0 };
        FILE *f;
        register_all();
        g_expect_rm = RDEV_TAB + 2u * 0x234u;
        phone(2, 3, PH_B);
        wait_log("the stored iAP2 phone is not connected: phone #");
        client_to_query(1);
        accept_client();
        sdp_answer(0x46);
        wait_call("rf_open7");
        ccb(2, 0, NULL, 0, NULL);
        wait_log("accepted our iAP2 channel: stored as the last iAP2 phone");
        f = fopen(P_LAST, "r"); CHECK(f && fgets(t, sizeof t, f)); fclose(f);
        CHECK(!strcmp(t, "A1A2A3A4A5A6\n"));
        ccb(4, 19, NULL, 0, NULL);                    /* our channel closes, the passenger leaves */
        { char x; CHECK(read_exact(1, (uint8_t *)&x, 2000) == 0); }
        phone(2, 0, NULL);
        wait_log("is down");
        g_expect_rm = RDEV_TAB + 0x234u;
        phone(1, 3, PH_A);                            /* the owner alone: tried as a new phone, stored back once our channel opens */
        wait_ncalls("sdp_query", 2);
        CHECK(g_rm_ok && count_log("is the only connected device: tried") == 2);
        accept_client();
        sdp_answer(0x46);
        wait_ncalls("rf_open", 2);
        ccb(2, 0, NULL, 0, NULL);
        for (i = 0; i < 400 && count_log("accepted our iAP2 channel: stored as the last iAP2 phone") < 2; i++) msleep(10);   /* review 2 L2 */
        CHECK(count_log("accepted our iAP2 channel: stored as the last iAP2 phone") == 2);
        f = fopen(P_LAST, "r"); CHECK(f && fgets(t, sizeof t, f)); fclose(f);
        CHECK(!strcmp(t, "112233445566\n"));
        return 0;
    }
    if (!strcmp(c, "client_stored_first")) {          /* review 2 M1: a candidate stays connected between its retries, the stored phone comes:
                                                         the stored phone is chosen */
        register_all();
        g_expect_rm = RDEV_TAB + 2u * 0x234u;
        phone(2, 3, PH_B);
        client_to_query(1);
        accept_client();
        sdp_answer(0x11);                             /* not a search answer: the attempt fails, the next one after the retry gap */
        wait_log("attempt 1 failed");
        g_expect_rm = RDEV_TAB + 0x234u;
        phone(1, 3, PH_A);
        wait_log("is no longer tried as a new iAP2 phone: the stored phone is connected");
        wait_ncalls("sdp_query", 2);
        CHECK(g_rm_ok);
        accept_client();
        return 0;
    }
    if (!strcmp(c, "client_stored_opens")) {          /* the stored phone opens its own channel while a candidate's SDP query runs: back to it,
                                                         nothing of the candidate stored, no open of ours */
        char t[32] = { 0 };
        FILE *f;
        register_all();
        g_expect_rm = RDEV_TAB + 2u * 0x234u;
        phone(2, 3, PH_B);
        client_to_query(1);
        accept_client();
        close(g_cs); g_cs = -1;
        phone(1, 3, PH_A);
        srv_cb_rm(1, 1);
        accept_client();
        wait_call("respond1");
        srv_cb_rm(2, 1);
        wait_log("(it is the stored last phone)");
        sdp_answer(0x46);
        msleep(300);
        CHECK(count_calls("rf_open") == 0);
        f = fopen(P_LAST, "r"); CHECK(f && fgets(t, sizeof t, f)); fclose(f);
        CHECK(!strcmp(t, "112233445566\n"));
        return 0;
    }
    if (!strcmp(c, "client_other_both")) {            /* the stored phone and another one connected: the stored one only */
        register_all();
        phone(2, 3, PH_B);
        phone(1, 3, PH_A);
        client_to_query(1);
        accept_client();
        CHECK(g_rm_ok && !log_has("is the only connected device"));
        return 0;
    }
    if (!strcmp(c, "client_kill") || !strcmp(c, "client_switch_off")) {     /* kill switch / switch removed after start: no attempt */
        register_all();
        if (!strcmp(c, "client_kill")) touch(P_OFF); else unlink(P_CLON);
        phone(1, 3, PH_A);
        wait_log(!strcmp(c, "client_kill") ? "kill switch present: no attempt" : "was removed: no attempt");
        msleep(300);
        CHECK(client_calls() == 0);
        return 0;
    }
    if (!strcmp(c, "client_nodaemon")) {              /* no daemon: no query (a phone link is never opened without a daemon behind it) */
        wlcp_test_set_port(1);
        register_all();
        phone(1, 3, PH_A);
        wait_log("daemon not reachable");
        msleep(300);
        CHECK(client_calls() == 0 && !exists(P_CGUARD));
        return 0;
    }
    if (!strcmp(c, "client_link_gone")) {             /* the link drops between the SDP answer and the open: no RF_OpenClientChannel */
        register_all();
        phone(1, 3, PH_A);
        client_to_query(1);
        accept_client();
        phone(1, 4, NULL);
        sdp_answer(0x46);
        {   /* either the SDP result sees the link gone, or (a loaded machine) the table watch saw it first: no open either way */
            int i;
            for (i = 0; i < 300 && !log_has("the phone's link is gone") && !log_has("link of the last iAP2 phone is down"); i++) msleep(10);
            CHECK(log_has("the phone's link is gone") || log_has("link of the last iAP2 phone is down"));
        }
        msleep(200);
        CHECK(count_calls("rf_open") == 0);
        return 0;
    }
    if (!strcmp(c, "client_marker_link")) {          /* review F6: a dangling symlink planted as the attempt marker: replaced, target never created */
        char tgt[300];
        snprintf(tgt, sizeof tgt, "%s/cg_target", W);
        CHECK(symlink(tgt, P_CGUARD) == 0);           /* dangling: the start-up check (stat) does not see it */
        register_all();
        CHECK(log_has("client open mode ON"));
        phone(1, 3, PH_A);
        client_to_query(1);
        CHECK(is_regular(P_CGUARD) && !lexists(tgt));
        accept_client();
        return 0;
    }
    if (!strcmp(c, "client_last_link")) {            /* review F6: the last-phone file as a symlink is not read (host has O_NOFOLLOW) */
        char tgt[300];
        snprintf(tgt, sizeof tgt, "%s/last_target", W);
        CHECK(rename(P_LAST, tgt) == 0);
        CHECK(symlink(tgt, P_LAST) == 0);
        register_all();
        CHECK(log_has("client open mode ON") && log_has("no last iAP2 phone yet"));
        phone(1, 3, PH_A);
        srv_cb_rm(1, 1);                              /* the phone opens its own (within the delay): stored as a fresh regular file, the target untouched */
        accept_client();
        wait_call("respond1");
        srv_cb_rm(2, 1);
        wait_log("stored as the last iAP2 phone");
        CHECK(is_regular(P_LAST) && exists(tgt));
        return 0;
    }
    return 1;
}

/* ---- BT release (bridge library): the request file of airplayd closes the phone's iAP2 channel (RF_CloseChannel on the server channel) ---- */
static void write_req(const char *txt)
{
    char tmp[300];
    FILE *f;
    snprintf(tmp, sizeof tmp, "%s.new", P_RREQ);
    f = fopen(tmp, "w");
    CHECK(f != NULL);
    fputs(txt, f);
    fclose(f);
    CHECK(rename(tmp, P_RREQ) == 0);
}
#define REQ "v=1\nts_ms=123456\n"
static void wait_req_gone(void)
{
    int i;
    for (i = 0; i < 300 && exists(P_RREQ); i++) msleep(10);
    CHECK(!exists(P_RREQ));
}
static void write_ro(const char *txt);
/* state files of the other processes (written as .new and renamed, as they do) */
static void write_state(const char *path, const char *txt)
{
    char tmp[300];
    FILE *f;
    snprintf(tmp, sizeof tmp, "%s.new", path);
    f = fopen(tmp, "w");
    CHECK(f != NULL);
    fputs(txt, f);
    fclose(f);
    CHECK(rename(tmp, path) == 0);
}
static void write_recv(const char *state)               /* airplayd's /ramdisk/wlcp/receiver-state */
{
    char t[128];
    snprintf(t, sizeof t, "v=1\nstate=%s\npid=4242\nport=7000\n", state);
    write_state(P_RECV, t);
}
static void write_sess(const char *state)               /* wlcpd's /ramdisk/wlcp/session-iap2 */
{
    char t[128];
    snprintf(t, sizeof t, "v=1\nstate=%s\nts_ms=99\n", state);
    write_state(P_SESS, t);
}
static void wait_sock_closed(void)
{
    int k;
    for (k = 0; k < 300 && wlcp_test_stat(9) != 0; k++) msleep(10);
    CHECK(wlcp_test_stat(9) == 0);
    close(g_cs); g_cs = -1;
}
/* client mode on, the last phone known, its link up: our own client channel to it opens (attempt 1) */
static void our_channel_open(void)
{
    phone(1, 3, PH_A);
    client_to_query(1);
    accept_client();
    sdp_answer(0x46);
    wait_call("rf_open7");
    ccb(2, 0, NULL, 0, NULL);
    wait_log("our channel to phone #");
}
static int release_case(const char *c)
{
    unsigned port = listen_on(0);
    wlcp_test_set_port(port);
    if (!strcmp(c, "release_off")) {                  /* switch off: request read and removed, ignored, no call */
        register_all();
        CHECK(log_has("bt release: available (switch read per request)"));
        open_channel();
        write_req(REQ);
        wait_log("ignored: switch ");
        wait_req_gone();
        msleep(500);                                  /* well past the delay */
        CHECK(count_calls("rf_close") == 0 && wlcp_test_stat(8) == 1 && !exists(P_RGUARD));
        CHECK(log_has("bt release: request (airplayd ts_ms 123456) ignored: switch "));
        return 0;
    }
    touch(P_RELON);
    if (!strcmp(c, "release_happy")) {                /* exactly one RF_CloseChannel after the delay; channel stays registered; next open works */
        register_all();
        CHECK(log_has("bt release: available") && log_has("client open mode off (no "));
        open_channel();
        write_req(REQ);
        wait_log("accepted: RF_CloseChannel on the phone's iAP2 channel in 300 ms");
        CHECK(!exists(P_RREQ));
        msleep(120);
        CHECK(count_calls("rf_close") == 0 && wlcp_test_rel(0) == 1);    /* not before the delay */
        wait_call("rf_close_srv");
        CHECK(g_rguard_at_close == 1);                /* marker written before the call */
        wait_log("bt release: RF_CloseChannel rc=2: disconnect started");
        CHECK(exists(P_RGUARD) && wlcp_test_rel(0) == 2);
        write_req(REQ);                               /* a second request while the close runs: ignored */
        wait_log("ignored: a release is already pending or running");
        cb(4, 0, NULL, 0, NULL);                      /* the stack's close event */
        wait_log("the phone's iAP2 channel is closed (the server channel stays registered), marker removed");
        CHECK(!exists(P_RGUARD) && wlcp_test_rel(0) == 0);
        { char x; CHECK(read_exact(1, (uint8_t *)&x, 2000) == 0); }     /* daemon socket closed as for a phone close */
        write_req(REQ);                               /* no channel open: ignored */
        wait_log("ignored: no open iAP2 channel");
        CHECK(count_calls("rf_close") == 1 && count_calls("dereg") == 0);
        close(g_cs); g_cs = -1;
        open_channel();                               /* the phone opens iAP2 again on the same registered channel */
        CHECK(count_calls("respond1") == 2);
        write_req(REQ);                               /* a new connection: released again, once */
        wait_ncalls("rf_close_srv", 2);
        msleep(300);
        CHECK(count_calls("rf_close") == 2);
        return 0;
    }
    if (!strcmp(c, "release_closed")) {               /* request while nothing is open (also a stale one at start): ignored and removed */
        write_req(REQ);                               /* left over from before the start */
        register_all();
        wait_log("ignored: no open iAP2 channel");
        wait_req_gone();
        write_req("garbage\n");
        wait_log("(airplayd ts_ms ?) ignored: not a v=1 request");
        wait_req_gone();
        open_channel();
        msleep(500);
        CHECK(count_calls("rf_close") == 0);
        return 0;
    }
    if (!strcmp(c, "release_phone_first")) {          /* the phone closes before the delay: dropped, no call; the next connection is released */
        register_all();
        open_channel();
        write_req(REQ);
        wait_log(") accepted: RF_CloseChannel");
        cb(4, 0, NULL, 0, NULL);
        wait_log("pending release dropped: the phone closed the channel first");
        msleep(500);
        CHECK(count_calls("rf_close") == 0 && wlcp_test_rel(0) == 0 && !exists(P_RGUARD));
        { int k; for (k = 0; k < 300 && wlcp_test_stat(9) != 0; k++) msleep(10); }
        close(g_cs); g_cs = -1;
        open_channel();
        write_req(REQ);
        wait_call("rf_close_srv");
        msleep(300);
        CHECK(count_calls("rf_close") == 1);
        return 0;
    }
    if (!strcmp(c, "release_rc1") || !strcmp(c, "release_rc13") || !strcmp(c, "release_rc12")) {
        rc_srvclose = !strcmp(c, "release_rc1") ? 1 : !strcmp(c, "release_rc13") ? 0x13 : 0x12;
        register_all();
        open_channel();
        write_req(REQ);
        wait_call("rf_close_srv");
        if (rc_srvclose == 1) {                       /* nothing started: marker removed, never again for this connection */
            wait_log("rc=1: the stack started no close");
            CHECK(!exists(P_RGUARD) && wlcp_test_rel(0) == 0 && wlcp_test_rel(1) == 1);
            write_req(REQ);
            wait_log("ignored: this connection was already released once");
        } else if (rc_srvclose == 0x13) {             /* being disconnected already: wait for event 4 */
            wait_log("rc=19: already being disconnected");
            CHECK(exists(P_RGUARD) && wlcp_test_rel(0) == 2);
            cb(4, 0, NULL, 0, NULL);
            wait_log("stays registered), marker removed");
            CHECK(!exists(P_RGUARD));
        } else {                                      /* invariant violated: release off for this btstack run */
            wait_log("rc=0x12: invariant violated");
            CHECK(!exists(P_RGUARD) && wlcp_test_rel(1) == 0);
            cb(4, 0, NULL, 0, NULL);
            { int k; for (k = 0; k < 300 && wlcp_test_stat(9) != 0; k++) msleep(10); }
            close(g_cs); g_cs = -1;
            open_channel();
            write_req(REQ);
            wait_log("ignored: RF_CloseChannel answered 0x12 earlier in this btstack run");
        }
        msleep(500);
        CHECK(count_calls("rf_close") == 1);
        return 0;
    }
    if (!strcmp(c, "release_marker")) {               /* marker of an unfinished release at start: unavailable for this run; client line unchanged */
        touch(P_RGUARD);
        register_all();
        CHECK(log_has("bt release: unavailable: marker ") && log_has("client open mode off (no ") && wlcp_test_rel(1) == 0);
        open_channel();
        write_req(REQ);
        wait_log("ignored: marker ");
        msleep(500);
        CHECK(count_calls("rf_close") == 0 && exists(P_RGUARD));
        return 0;
    }
    if (!strcmp(c, "release_btsym") || !strcmp(c, "release_identity")) {  /* client identity check failed: release unavailable, same reason */
        touch(P_CLON);
        if (!strcmp(c, "release_btsym")) wlcp_test_bt_sym = g_buf + 0x2d5918;
        else g_buf[0x2774dc + 5] ^= 1;                /* the text hash differs too: only the start lines are looked at */
        if (!strcmp(c, "release_identity")) {
            start();
            CHECK(log_has("client open mode off: identity mismatch at 0x2774dc (RF_OpenClientChannel)"));
            CHECK(log_has("bt release: unavailable: identity mismatch at 0x2774dc (RF_OpenClientChannel)"));
            CHECK(wlcp_test_rel(1) == 0 && wlcp_test_rel(2) == 0);
            return 0;
        }
        register_all();
        CHECK(log_has("client open mode off: identity mismatch (the stack context bt is not at 0x2d5914)"));
        CHECK(log_has("bt release: unavailable: identity mismatch (the stack context bt is not at 0x2d5914)"));
        open_channel();
        write_req(REQ);
        wait_log("ignored: identity mismatch");
        msleep(500);
        CHECK(count_calls("rf_close") == 0);
        return 0;
    }
    if (!strcmp(c, "release_kill")) {                 /* kill switch present after start: ignored */
        register_all();
        open_channel();
        touch(P_OFF);
        write_req(REQ);
        wait_log("ignored: kill switch present");
        msleep(500);
        CHECK(count_calls("rf_close") == 0);
        return 0;
    }
    if (!strcmp(c, "release_switch_late")) {          /* switch removed and created again without a restart: read per request */
        unlink(P_RELON);
        register_all();
        open_channel();
        write_req(REQ);
        wait_log("ignored: switch ");
        touch(P_RELON);
        write_req(REQ);
        wait_call("rf_close_srv");
        msleep(300);
        CHECK(count_calls("rf_close") == 1);
        return 0;
    }
    if (!strcmp(c, "release_client")) {               /* review F1: OUR client channel is the open one: closed through the client close, once */
        touch(P_CLON);
        write_last(PH_A);
        g_expect_rm = RDEV_TAB + 0x234u;
        register_all();
        CHECK(log_has("client open mode ON") && log_has("bt release: available"));
        our_channel_open();
        write_req(REQ);
        wait_log("bt release: request (airplayd ts_ms 123456) accepted: RF_CloseChannel on our own iAP2 client channel to the phone in 300 ms");
        CHECK(log_has("bt release latch set"));
        msleep(120);
        CHECK(count_calls("rf_close") == 0 && wlcp_test_rel(0) == 1 && wlcp_test_rel(4) == 1);    /* not before the delay */
        wait_call("rf_close");
        CHECK(g_rguard_at_cclose == 1 && count_calls("rf_close_srv") == 0);                       /* marker before the call, our channel only */
        wait_log("client: RF_CloseChannel (bt release) rc=2");
        wait_log("bt release: our client channel: RF_CloseChannel rc=2, waiting for the close event");
        CHECK(exists(P_RGUARD) && wlcp_test_rel(0) == 2 && wlcp_test_cl(0) == 5 && wlcp_test_stat(8) == 1);
        write_req(REQ);                               /* a second request while the close runs: ignored */
        wait_log("ignored: a release is already pending or running");
        ccb(4, 0, NULL, 0, NULL);                     /* the stack's close event on our channel */
        wait_log("bt release: our iAP2 client channel to the phone is closed, marker removed");
        CHECK(log_has("client: rfcomm closed, reason 0 (closed as asked)"));
        CHECK(!exists(P_RGUARD) && wlcp_test_rel(0) == 0 && wlcp_test_stat(8) == 0 && wlcp_test_cl(0) == 0);
        { char x; CHECK(read_exact(1, (uint8_t *)&x, 2000) == 0); }     /* daemon socket closed */
        wait_log("bt release latch cleared: the wireless session is over (");   /* no session file in this case */
        msleep(700);                                  /* the phone's link stays up: no new attempt of ours in this link-up */
        CHECK(count_calls("sdp_query") == 1 && count_calls("rf_open") == 1 && count_calls("rf_close") == 1 && wlcp_test_cl(4) == 1);
        write_req(REQ);
        wait_log("ignored: no open iAP2 channel");
        return 0;
    }
    if (!strcmp(c, "release_client_once")) {         /* review F1: once per open of our channel; the stack answers 1 (event 4 came first) */
        touch(P_CLON);
        write_last(PH_A);
        g_expect_rm = RDEV_TAB + 0x234u;
        register_all();
        our_channel_open();
        g_fstate = 0;                                 /* the fake stack: our channel is already gone from its slot -> rc 1 */
        write_req(REQ);
        wait_call("rf_close");
        wait_log("bt release: our client channel: RF_CloseChannel rc=1: the stack started no close, nothing more for this connection");
        CHECK(!exists(P_RGUARD) && wlcp_test_rel(0) == 0);
        write_req(REQ);                               /* same open: never a second close */
        wait_log("ignored: this connection was already released once");
        msleep(500);
        CHECK(count_calls("rf_close") == 1);
        return 0;
    }
    if (!strcmp(c, "release_latch")) {               /* review F1b: server channel released; the link drops and comes back mid-session: no attempt
                                                        until the session is over (state=closed) */
        touch(P_CLON);
        write_last(PH_A);
        g_expect_rm = RDEV_TAB + 0x234u;
        write_sess("authenticated");
        register_all();
        phone(1, 3, PH_A);
        wait_log("link of the last iAP2 phone #");
        srv_cb_rm(1, 1);
        accept_client();
        wait_call("respond1");
        srv_cb_rm(2, 1);
        wait_stat(9, 1);
        write_req(REQ);
        wait_log("accepted: RF_CloseChannel on the phone's iAP2 channel");
        wait_log("bt release latch set: no automatic client attempt");
        wait_call("rf_close_srv");
        cb(4, 0, NULL, 0, NULL);
        wait_log("stays registered), marker removed");
        wait_sock_closed();
        phone(1, 0, NULL);                            /* the phone's Bluetooth link drops and comes back during the wireless session */
        wait_log("is down");
        phone(1, 3, PH_A);
        wait_log("client: no attempt: a BT release in this wireless session holds the client mode back");
        write_sess("restarting");
        msleep(700);
        CHECK(count_calls("sdp_query") == 0 && wlcp_test_latch() == 1 && wlcp_test_cl(4) == 0);
        write_sess("closed");                         /* the wireless session is over */
        wait_log("bt release latch cleared: the wireless session is over (");
        CHECK(log_has("says state=closed)"));
        wait_ncalls("sdp_query", 1);                  /* the link-up's normal attempt */
        accept_client();
        CHECK(wlcp_test_latch() == 0);
        return 0;
    }
    if (!strcmp(c, "release_latch_gone")) {          /* review F1b: our client channel released; the session file disappears: latch cleared */
        touch(P_CLON);
        write_last(PH_A);
        g_expect_rm = RDEV_TAB + 0x234u;
        write_sess("identified");
        register_all();
        our_channel_open();
        write_req(REQ);
        wait_log("bt release latch set");
        wait_call("rf_close");
        ccb(4, 0, NULL, 0, NULL);
        wait_log("our iAP2 client channel to the phone is closed, marker removed");
        wait_sock_closed();
        phone(1, 0, NULL);
        wait_log("is down");
        phone(1, 3, PH_A);
        wait_log("client: no attempt: a BT release");
        msleep(600);
        CHECK(count_calls("sdp_query") == 1 && wlcp_test_latch() == 1);
        unlink(P_SESS);
        wait_log("bt release latch cleared: the wireless session is over (");
        CHECK(log_has("is gone)"));
        wait_ncalls("sdp_query", 2);
        accept_client();
        return 0;
    }
    if (!strcmp(c, "release_latch_reopen")) {        /* review F1b: an accepted bt-reopen request clears the latch (same link-up) */
        touch(P_CLON);
        write_last(PH_A);
        g_expect_rm = RDEV_TAB + 0x234u;
        write_sess("authenticated");
        write_recv("listening");
        register_all();
        phone(1, 3, PH_A);
        wait_log("link of the last iAP2 phone #");
        srv_cb_rm(1, 1);
        accept_client();
        wait_call("respond1");
        srv_cb_rm(2, 1);
        wait_stat(9, 1);
        write_req(REQ);
        wait_log("bt release latch set");
        wait_call("rf_close_srv");
        cb(4, 0, NULL, 0, NULL);
        wait_log("stays registered), marker removed");
        wait_sock_closed();
        msleep(400);
        CHECK(count_calls("sdp_query") == 0 && wlcp_test_latch() == 1);
        write_ro("v=1\nts_ms=31\n");
        wait_log("bt reopen: request (airplayd ts_ms 31) accepted");
        wait_log("bt release latch cleared: a bt reopen request was accepted");
        wait_ncalls("sdp_query", 1);
        accept_client();
        CHECK(log_has("bt reopen: request (airplayd ts_ms 31): our attempt starts"));
        return 0;
    }
    if (!strcmp(c, "release_fifo")) {                 /* review F6: a FIFO under the request name neither blocks the worker nor counts as a request */
        register_all();
        open_channel();
        CHECK(mkfifo(P_RREQ, 0644) == 0);
        wait_log("bt release: request (airplayd ts_ms ?) ignored: not a regular file");
        wait_req_gone();
        write_req(REQ);                               /* the worker is alive: the next real request works */
        wait_call("rf_close_srv");
        return 0;
    }
    if (!strcmp(c, "release_marker_link")) {          /* review F6: a symlink planted as the release marker is replaced, its target never created */
        char tgt[300];
        snprintf(tgt, sizeof tgt, "%s/rg_target", W);
        register_all();
        open_channel();
        CHECK(symlink(tgt, P_RGUARD) == 0);
        write_req(REQ);
        wait_call("rf_close_srv");
        CHECK(g_rguard_at_close == 1 && is_regular(P_RGUARD) && !lexists(tgt));
        cb(4, 0, NULL, 0, NULL);
        wait_log("stays registered), marker removed");
        CHECK(!lexists(P_RGUARD) && !lexists(tgt));
        return 0;
    }
    return 1;
}

/* ---- reopen after the cable (bridge library, client mode): the request file of airplayd lets one more round of attempts start ---- */
static void write_ro(const char *txt)
{
    char tmp[300];
    FILE *f;
    snprintf(tmp, sizeof tmp, "%s.new", P_ROREQ);
    f = fopen(tmp, "w");
    CHECK(f != NULL);
    fputs(txt, f);
    fclose(f);
    CHECK(rename(tmp, P_ROREQ) == 0);
}
static void wait_ro_gone(void)
{
    int i;
    for (i = 0; i < 300 && exists(P_ROREQ); i++) msleep(10);
    CHECK(!exists(P_ROREQ));
}
#define ROREQ "v=1\nts_ms=777000\n"
/* the phone's link is up, the phone opened its own iAP2 channel during this link-up and closed it again (the wired session took over):
 * the client mode has no attempt left in this link-up */
static void phone_own_then_close(void)
{
    phone(1, 3, PH_A);
    wait_log("link of the last iAP2 phone #");
    srv_cb_rm(1, 1);
    accept_client();
    wait_call("respond1");
    srv_cb_rm(2, 1);
    wait_stat(9, 1);
    cb(4, 0, NULL, 0, NULL);
    { int k; for (k = 0; k < 300 && wlcp_test_stat(9) != 0; k++) msleep(10); }
    CHECK(wlcp_test_stat(9) == 0);
    close(g_cs); g_cs = -1;
    msleep(600);                                      /* well past the client delay: still nothing of ours */
    CHECK(client_calls() == 0 && wlcp_test_cl(4) == 1);
}
static int reopen_case(const char *c)
{
    unsigned port = listen_on(0);
    wlcp_test_set_port(port);
    g_expect_rm = RDEV_TAB + 0x234u;
    if (!strcmp(c, "reopen_off")) {                   /* client mode off: request read, removed, ignored; nothing else (also a bad one) */
        phone(1, 3, PH_A);
        register_all();
        CHECK(log_has("client open mode off (no "));
        write_ro(ROREQ);
        wait_log("bt reopen: request (airplayd ts_ms 777000) ignored: client open mode is off");
        wait_ro_gone();
        write_ro("v=2\nts_ms=5\n");
        wait_log("bt reopen: request (airplayd ts_ms 5) ignored: not a v=1 request");
        wait_ro_gone();
        msleep(500);
        CHECK(client_calls() == 0 && !log_has("client:") && wlcp_test_ro() == 0);
        return 0;
    }
    touch(P_CLON);
    write_last(PH_A);
    write_recv("listening");                          /* airplayd's receiver listens again (review F4) */
    if (!strcmp(c, "reopen_happy")) {                 /* channel earlier in this link-up, now none: exactly one new attempt, SDP then open */
        uint8_t d[4] = { 1, 2, 3, 4 }, got[4];
        register_all();
        phone_own_then_close();
        write_ro(ROREQ);
        wait_log("bt reopen: request (airplayd ts_ms 777000) accepted: link of phone #");
        CHECK(log_has("(this link-up had a channel, 0 attempts)"));
        wait_ro_gone();
        client_to_query(1);
        accept_client();
        wait_log("bt reopen: request (airplayd ts_ms 777000): our attempt starts ");
        CHECK(log_has("client: attempt 1 of 3"));
        sdp_answer(0x46);
        wait_call("rf_open7");
        CHECK(g_cchan_ok);
        CHECK(calls_eq(7, "reg", "sdp_add", "sdp_add", "respond1", "sdp_query0", "sdp_parse", "rf_open7"));
        ccb(2, 0, NULL, 0, NULL);
        wait_log("our channel to phone #");
        ccb(5, 0, d, 4, NULL);
        CHECK(read_exact(4, got, 2000) == 4 && memcmp(got, d, 4) == 0);
        CHECK(wlcp_test_ro() == 0 && !exists(P_CGUARD));
        msleep(600);
        CHECK(count_calls("sdp_query") == 1 && count_calls("rf_open") == 1);
        CHECK(!log_has("112233445566") && !log_has("11:22:33"));
        write_ro(ROREQ);                              /* our channel is open: nothing to reopen */
        wait_log("ignored: our client channel is open: nothing to reopen");
        ccb(4, 19, NULL, 0, NULL);                    /* our channel closes: no further attempt without a new request */
        msleep(600);
        CHECK(count_calls("sdp_query") == 1);
        return 0;
    }
    if (!strcmp(c, "reopen_open")) {                  /* the phone's channel is open: ignored, removed, nothing of ours */
        register_all();
        phone(1, 3, PH_A);
        wait_log("link of the last iAP2 phone #");
        srv_cb_rm(1, 1);
        accept_client();
        wait_call("respond1");
        srv_cb_rm(2, 1);
        wait_stat(9, 1);
        write_ro(ROREQ);
        wait_log("bt reopen: request (airplayd ts_ms 777000) ignored: the phone's iAP2 channel is open: nothing to reopen");
        wait_ro_gone();
        msleep(600);
        CHECK(client_calls() == 0 && wlcp_test_ro() == 0);
        return 0;
    }
    if (!strcmp(c, "reopen_link_down")) {             /* the phone's link is not up: ignored (its next link-up opens by itself) */
        register_all();
        write_ro(ROREQ);
        wait_log("ignored: the link of the last iAP2 phone is not up");
        wait_ro_gone();
        msleep(400);
        CHECK(client_calls() == 0 && wlcp_test_ro() == 0);
        phone(1, 3, PH_A);                            /* the normal link-up path still works */
        wait_ncalls("sdp_query", 1);
        return 0;
    }
    if (!strcmp(c, "reopen_transient")) {            /* another link being set up, then no daemon: the request waits, then the attempt starts */
        register_all();
        phone_own_then_close();
        phone(2, 1, PH_B);                            /* the stack is not quiet */
        wlcp_test_set_port(1);                        /* and the daemon is away */
        write_ro(ROREQ);
        wait_log(") accepted: link of phone #");
        wait_log("client: another link is being set up or torn down: attempt deferred");
        msleep(300);
        CHECK(client_calls() == 0 && wlcp_test_ro() == 1);
        phone(2, 3, PH_B);                            /* quiet again */
        wait_log("client: daemon not reachable");
        msleep(300);
        CHECK(client_calls() == 0 && wlcp_test_ro() == 1 && !exists(P_CGUARD));
        wlcp_test_set_port(port);                     /* the daemon is back, well within the wait */
        wait_ncalls("sdp_query", 1);
        accept_client();
        wait_log("our attempt starts");
        CHECK(wlcp_test_ro() == 0 && !log_has("expired"));
        sdp_answer(0x46);
        wait_call("rf_open7");
        return 0;
    }
    if (!strcmp(c, "reopen_expire")) {               /* the daemon stays away: the request expires (one line), the gates are back */
        register_all();
        phone_own_then_close();
        wlcp_test_set_port(1);
        write_ro(ROREQ);
        wait_log(") accepted: link of phone #");
        wait_log("bt reopen: request (airplayd ts_ms 777000) expired after 1 s without an attempt (last reason: the daemon is not reachable)");
        CHECK(wlcp_test_ro() == 0 && wlcp_test_cl(4) == 1 && wlcp_test_cl(2) == 0);
        wlcp_test_set_port(port);
        msleep(800);
        CHECK(client_calls() == 0);                   /* expired: no attempt in this link-up any more */
        write_ro(ROREQ);                              /* a new request: a new chance */
        wait_ncalls("sdp_query", 1);
        accept_client();
        return 0;
    }
    if (!strcmp(c, "reopen_delay")) {                /* review F2: an armed request still waits until the link has been up 4 s (300 ms here) */
        unsigned long long t_up, t_acc, t_att;
        register_all();
        phone(1, 3, PH_A);
        wait_log("link of the last iAP2 phone #");
        srv_cb_rm(1, 1);                              /* the phone opens and closes its own channel right after the link-up */
        accept_client();
        wait_call("respond1");
        srv_cb_rm(2, 1);
        wait_stat(9, 1);
        cb(4, 0, NULL, 0, NULL);
        wait_sock_closed();
        write_ro(ROREQ);
        wait_log(") accepted: link of phone #");
        wait_ncalls("sdp_query", 1);
        accept_client();
        wait_log("our attempt starts");
        t_up = log_ts("link of the last iAP2 phone #");
        t_acc = log_ts(") accepted: link of phone #");
        t_att = log_ts("client: attempt 1 of 3");
        CHECK(t_up > 0 && t_acc >= t_up && t_att >= t_acc);
        CHECK(t_att - t_up >= 300);                   /* never before the link-up delay */
        if (t_acc - t_up >= 300) fprintf(stderr, "note: reopen_delay: the request was accepted only %llu ms after the link-up (slow host), the "
                                                 "delay was not exercised this time\n", t_acc - t_up);
        return 0;
    }
    if (!strcmp(c, "reopen_rate")) {                 /* review F3: one accepted request per 2 s (60 s on the unit), 2 per link-up */
        register_all();
        phone_own_then_close();
        write_ro("v=1\nts_ms=1\n");
        wait_log("(airplayd ts_ms 1) accepted");
        wait_ncalls("sdp_query", 1);
        accept_client();
        sdp_answer(0x46);
        wait_ncalls("rf_open7", 1);
        ccb(2, 0, NULL, 0, NULL);
        wait_log("our channel to phone #");
        ccb(4, 19, NULL, 0, NULL);
        wait_sock_closed();
        write_ro("v=1\nts_ms=2\n");                   /* too soon after the first */
        wait_log("(airplayd ts_ms 2) ignored: rate limit: one accepted request per 2 s");
        msleep(2100);
        write_ro("v=1\nts_ms=3\n");
        wait_log("(airplayd ts_ms 3) accepted");
        wait_ncalls("sdp_query", 2);
        accept_client();
        sdp_answer(0x46);
        wait_ncalls("rf_open7", 2);
        ccb(2, 0, NULL, 0, NULL);
        wait_ncalls("rf_open7", 2);
        { int k; for (k = 0; k < 300 && wlcp_test_stat(8) == 0; k++) msleep(10); }
        ccb(4, 19, NULL, 0, NULL);
        wait_sock_closed();
        msleep(2100);
        write_ro("v=1\nts_ms=4\n");                   /* third in this link-up */
        wait_log("(airplayd ts_ms 4) ignored: rate limit: 2 requests were accepted during this link-up already");
        msleep(400);
        CHECK(count_calls("sdp_query") == 2 && wlcp_test_ro() == 0);
        phone(1, 0, NULL);                            /* a new link-up: its own attempt, and the per-link-up count starts again */
        wait_log("is down");
        phone(1, 3, PH_A);
        wait_ncalls("sdp_query", 3);
        accept_client();
        sdp_answer(0x46);
        wait_ncalls("rf_open7", 3);
        ccb(2, 0, NULL, 0, NULL);
        { int k; for (k = 0; k < 300 && wlcp_test_stat(8) == 0; k++) msleep(10); }
        ccb(4, 19, NULL, 0, NULL);
        wait_sock_closed();
        write_ro("v=1\nts_ms=5\n");
        wait_log("(airplayd ts_ms 5) accepted");
        wait_ncalls("sdp_query", 4);
        accept_client();
        return 0;
    }
    if (!strcmp(c, "reopen_receiver")) {             /* review F4: only while airplayd's receiver listens, checked again before the attempt */
        register_all();
        phone_own_then_close();
        unlink(P_RECV);
        write_ro("v=1\nts_ms=1\n");
        wait_log("(airplayd ts_ms 1) ignored: the receiver is not listening");
        write_recv("yielded");                        /* a cable session holds the receiver */
        write_ro("v=1\nts_ms=2\n");
        wait_log("(airplayd ts_ms 2) ignored: the receiver is not listening");
        write_state(P_RECV, "v=2\nstate=listening\n");   /* unknown format: not listening */
        write_ro("v=1\nts_ms=3\n");
        wait_log("(airplayd ts_ms 3) ignored: the receiver is not listening");
        write_recv("listening");
        phone(2, 1, PH_B);                            /* the stack is busy: the accepted request waits */
        write_ro("v=1\nts_ms=4\n");
        wait_log("(airplayd ts_ms 4) accepted");
        wait_log("attempt deferred");
        write_recv("yielded");                        /* the cable came back meanwhile */
        phone(2, 3, PH_B);
        wait_log("bt reopen: request (airplayd ts_ms 4) dropped: the receiver is not listening any more");
        msleep(500);
        CHECK(client_calls() == 0 && wlcp_test_ro() == 0 && wlcp_test_cl(4) == 1 && wlcp_test_cl(2) == 0 && !exists(P_CGUARD));
        return 0;
    }
    if (!strcmp(c, "reopen_symlink")) {              /* review F6: request and state files: no symlink (host has O_NOFOLLOW), no FIFO */
        char tgt[300], rtgt[300];
        FILE *f;
        snprintf(tgt, sizeof tgt, "%s/ro_target", W);
        snprintf(rtgt, sizeof rtgt, "%s/recv_target", W);
        register_all();
        phone_own_then_close();
        f = fopen(tgt, "w"); CHECK(f != NULL); fputs(ROREQ, f); fclose(f);
        CHECK(symlink(tgt, P_ROREQ) == 0);
        wait_log("bt reopen: request (airplayd ts_ms ?) ignored: not a regular file");
        CHECK(!lexists(P_ROREQ) && exists(tgt));      /* the link removed, its target untouched */
        unlink(P_RECV);                               /* receiver state as a symlink to a "listening" file: not trusted */
        f = fopen(rtgt, "w"); CHECK(f != NULL); fputs("v=1\nstate=listening\n", f); fclose(f);
        CHECK(symlink(rtgt, P_RECV) == 0);
        write_ro("v=1\nts_ms=8\n");
        wait_log("(airplayd ts_ms 8) ignored: the receiver is not listening");
        unlink(P_RECV);                               /* and as a FIFO: no blocking, not listening */
        CHECK(mkfifo(P_RECV, 0644) == 0);
        write_ro("v=1\nts_ms=9\n");
        wait_log("(airplayd ts_ms 9) ignored: the receiver is not listening");
        unlink(P_RECV);
        write_recv("listening");                      /* the worker is alive: a real request works */
        write_ro("v=1\nts_ms=10\n");
        wait_log("(airplayd ts_ms 10) accepted");
        wait_ncalls("sdp_query", 1);
        accept_client();
        return 0;
    }
    if (!strcmp(c, "reopen_cap")) {                  /* the new round has 3 attempts too, then none; a request while one runs is ignored */
        int i;
        register_all();
        phone_own_then_close();
        write_ro(ROREQ);
        for (i = 1; i <= 3; i++) {
            wait_ncalls("sdp_query", i);
            accept_client();
            if (i == 1) {
                write_ro(ROREQ);
                wait_log("ignored: an attempt of ours is already running");
            }
            sdp_answer(0x48);
            wait_stat(9, 0);
            close(g_cs); g_cs = -1;
        }
        wait_log("3 attempts failed");
        msleep(800);
        CHECK(count_calls("sdp_query") == 3 && count_calls("rf_open") == 0 && !exists(P_CGUARD) && wlcp_test_ro() == 0);
        return 0;
    }
    return 1;
}
/* ---- page after a lost session. The fake connection manager answers as the binary does: register 5 while registered (clears 0x7c bytes),
 * create 2 (page) / 0 (link up), only with the stack locked and the handler registered; deregister 5 while it has a link ---- */
static uint8_t *g_h;
static void (*g_hcb)(void *, uint8_t, uint16_t);
static int g_locked, g_hreg, g_hlink, g_pguard_at_create, g_del5;
static uint32_t rc_create = 2;
static uint8_t g_paged[6];
static void f_lock(void) { if (g_held) die("the stack is locked with our mutex held"); g_locked++; }
static void f_unlock(void) { if (--g_locked < 0) die("the stack is unlocked twice"); }
static uint32_t f_cmadd(void *h, void (*cb_)(void *, uint8_t, uint16_t))
{
    rec("cm_add");
    if (g_hreg) return 5;
    memset(h, 0, 0x7c);
    g_h = h; g_hcb = cb_; g_hreg = 1;
    return 0;
}
static uint32_t f_cmcreate(void *h, const uint8_t *addr)
{
    rec("cm_create");
    if (!g_locked) die("the page is not made under the stack's lock");
    if (h != g_h || !g_hreg) die("the page is made with a handler that is not registered");
    memcpy(g_paged, addr, 6);
    g_pguard_at_create = exists(P_PGUARD);
    g_hlink = rc_create == 2 || rc_create == 0;
    return rc_create;
}
static uint32_t f_cmremove(void *h) { rec("cm_remove"); if (h != g_h || !g_hreg) return 0xd; g_hlink = 0; return 0; }
static uint32_t f_cmdel(void *h) { rec("cm_del"); if (h != g_h || !g_hreg) return 0xd; if (g_hlink || g_del5) return 5; g_hreg = 0; return 0; }
static void cm_event(unsigned e, unsigned status, unsigned err) { if (status) { g_h[0x10] = (uint8_t)err; g_hlink = 0; } g_hcb(g_h, (uint8_t)e, (uint16_t)status); }
#define PGREQ "v=1\nts_ms=888000\npage=1\n"
static void wait_pg(unsigned v) { int k; for (k = 0; k < 400; k++) { if (wlcp_test_pg(0) == v) return; msleep(10); } die("page state is %u, not %u", wlcp_test_pg(0), v); }
static int page_case(const char *c)
{
    unsigned port = listen_on(0);
    wlcp_test_set_port(port);
    g_expect_rm = RDEV_TAB + 0x234u;
    touch(P_CLON);
    if (strcmp(c, "page_nophone")) write_last(PH_A);
    write_recv("listening");
    if (strcmp(c, "page_off")) touch(P_PGON);
    if (!strcmp(c, "page_marker")) touch(P_PGUARD);
    if (!strcmp(c, "page_identity")) g_buf[0x243380] ^= 1;
    if (!strcmp(c, "page_identity")) {                /* (the text hash differs too then: only the page's own line is looked at) */
        start();
        CHECK(log_has("bt page: unavailable: identity mismatch at 0x243380") && log_has("client open mode ON") && wlcp_test_pg(1) == 0);
        return 0;
    }
    register_all();
    if (!strcmp(c, "page_marker")) {    /* no page in this run; the client mode is not touched by it */
        CHECK(log_has("bt page: unavailable: marker "));
        write_ro(PGREQ);
        wait_log("bt page: request (airplayd ts_ms 888000) ignored: ");
        phone(1, 3, PH_A);
        wait_ncalls("sdp_query", 1);
        CHECK(count_calls("cm_") == 0);
        return 0;
    }
    CHECK(log_has("bt page: available"));
    if (!strcmp(c, "page_off") || !strcmp(c, "page_nophone") || !strcmp(c, "page_receiver") || !strcmp(c, "page_kill") || !strcmp(c, "page_plain")) {
        const char *want = !strcmp(c, "page_off") ? "ignored: the phone's link is down and paging is off" : !strcmp(c, "page_nophone") ? "ignored: no stored iAP2 phone" :
                           !strcmp(c, "page_receiver") ? "ignored: the receiver is not listening" : !strcmp(c, "page_kill") ? "ignored: kill switch present" :
                           "ignored: the link of the last iAP2 phone is not up";
        if (!strcmp(c, "page_receiver")) write_recv("yielded");
        if (!strcmp(c, "page_kill")) touch(P_KILL1);
        write_ro(strcmp(c, "page_plain") ? PGREQ : ROREQ);          /* plain: a session that the phone or the user ended */
        wait_log(want);
        wait_ro_gone();
        msleep(400);
        CHECK(count_calls("cm_") == 0 && wlcp_test_pg(0) == 0 && !exists(P_PGUARD));
        return 0;
    }
    if (!strcmp(c, "page_linkup")) {                  /* the link is there: the reopen of before, no page */
        phone_own_then_close();
        write_ro(PGREQ);
        wait_log("bt reopen: request (airplayd ts_ms 888000) accepted: link of phone #");
        wait_ncalls("sdp_query", 1);
        CHECK(count_calls("cm_") == 0);
        return 0;
    }
    if (!strcmp(c, "page_busy")) {                    /* another link is being set up: no page before it is done; the phone comes itself: none at all */
        phone(2, 1, PH_B);
        write_ro(PGREQ);
        wait_ro_gone();
        msleep(400);
        CHECK(count_calls("cm_") == 0 && wlcp_test_pg(0) == 1);
        wlcp_test_set_port(1);                        /* (PH_B as the only device becomes the client mode's candidate: no attempt gets going) */
        phone(2, 3, PH_B);
        wait_call("cm_create");
        CHECK(memcmp(g_paged, PH_A, 6) == 0);         /* the stored phone, not the candidate */
        phone(1, 3, PH_A);
        cm_event(1, 0, 0);
        wait_log("bt page: the link is up");
        wlcp_test_set_port(port);
        wait_ncalls("sdp_query", 1);
        CHECK(g_rm_ok && count_calls("cm_create") == 1);
        return 0;
    }
    if (!strcmp(c, "page_comes")) {                   /* the phone comes by itself while the request waits */
        phone(1, 1, PH_A);
        write_ro(PGREQ);
        wait_ro_gone();
        msleep(200);
        phone(1, 3, PH_A);
        wait_log("dropped without a page: the phone is connected already");
        wait_ncalls("sdp_query", 1);
        CHECK(count_calls("cm_") == 0);
        return 0;
    }
    if (!strcmp(c, "page_expire")) {                  /* the stack is never quiet */
        phone(2, 5, PH_B);
        write_ro(PGREQ);
        wait_log("dropped without a page: another link is being set up or torn down");
        CHECK(count_calls("cm_") == 0 && wlcp_test_pg(0) == 0);
        return 0;
    }
    if (!strcmp(c, "page_refused")) rc_create = 0x16;
    if (!strcmp(c, "page_already")) rc_create = 0;
    if (!strcmp(c, "page_happy")) { write_sess("open"); }
    write_ro(PGREQ);
    wait_call("cm_create");
    CHECK(g_pguard_at_create && memcmp(g_paged, PH_A, 6) == 0);
    if (!strcmp(c, "page_refused")) {
        wait_log("the stack refused the page");
        wait_pg(0);
        CHECK(!g_hreg && !exists(P_PGUARD));
        return 0;
    }
    if (!strcmp(c, "page_happy") || !strcmp(c, "page_already")) {
        if (!strcmp(c, "page_happy")) {
            wait_pg(2);
            write_ro(PGREQ);
            wait_log("ignored: an earlier page is not finished");
            phone(1, 3, PH_A);
            cm_event(1, 0, 0);
        } else phone(1, 3, PH_A);
        wait_pg(3);
        CHECK(!exists(P_PGUARD));
        client_to_query(1);
        accept_client();
        sdp_answer(0x46);
        wait_call("rf_open7");
        ccb(2, 0, NULL, 0, NULL);
        wait_log("our channel to phone #");
        msleep(1800);                                 /* longer than the hold time: the channel keeps the handler */
        CHECK(g_hreg && count_calls("cm_remove") == 0 && wlcp_test_pg(2) == 0);
        ccb(4, 19, NULL, 0, NULL);
        wait_log("bt page: the iAP2 channel is closed; handler removed (rc 0, 0)");
        CHECK(!g_hreg && count_calls("cm_create") == 1 && count_calls("cm_remove") == 1 && !log_has("112233445566"));
        return 0;
    }
    if (!strcmp(c, "page_timeout")) {                 /* no answer: once per request, one per gap, none after three */
        int i;
        cm_event(1, 1, 4);
        wait_log("the phone did not answer (error 4, page timeout), no retry; handler removed (rc 0, 0)");
        CHECK(!g_hreg && count_calls("cm_remove") == 0 && !exists(P_PGUARD));
        write_ro(PGREQ);
        wait_log("ignored: rate limit");
        msleep(1000);
        CHECK(count_calls("cm_create") == 1);
        for (i = 2; i <= 3; i++) { write_ro(PGREQ); wait_ncalls("cm_create", i); cm_event(1, 1, 4); wait_pg(0); msleep(1100); }
        write_ro(PGREQ);
        wait_log("ignored: 3 pages in a row");
        CHECK(count_calls("cm_create") == 3);
        phone_own_then_close();                       /* the phone came by itself: the count starts again */
        phone(1, 0, PH_A);
        wait_log("link of the last iAP2 phone is down");
        write_ro(PGREQ);
        wait_ncalls("cm_create", 4);
        return 0;
    }
    if (!strcmp(c, "page_noevent")) {
        wait_log("bt page: no result from the stack in time; handler removed (rc 0, 0)");
        CHECK(!g_hreg && count_calls("cm_remove") == 1 && !exists(P_PGUARD));
        return 0;
    }
    if (!strcmp(c, "page_nochannel") || !strcmp(c, "page_gone")) {     /* link up, but nothing comes of it */
        cm_event(1, 0, 0);
        wait_pg(3);
        if (!strcmp(c, "page_gone")) { cm_event(3, 0, 0); wait_log("bt page: the link is down; handler removed (rc 0, 0)"); }
        else wait_log("bt page: no iAP2 channel came: the link is given up; handler removed (rc 0, 0)");
        CHECK(!g_hreg && wlcp_test_pg(2) == 1);
        return 0;
    }
    if (!strcmp(c, "page_stuck") || !strcmp(c, "page_overrun")) {      /* the handler does not leave, or is larger than known: no page ever again */
        if (!strcmp(c, "page_stuck")) g_del5 = 1; else g_h[0x7c] = 0;
        cm_event(1, 1, 4);
        wait_log("bt page: paging stopped for this btstack run");
        msleep(1100);
        write_ro(PGREQ);
        wait_log("ignored: paging stopped for this btstack run");
        CHECK(count_calls("cm_add") == 1);
        return 0;
    }
    return 1;
}
#endif

int main(int argc, char **argv)
{
    const char *c = argc > 1 ? argv[1] : "";
    char b[300];
    int i;
    if (argc < 3) return 2;
    W = argv[2];
    snprintf(P_LOG, sizeof P_LOG, "%s/log", W);
    snprintf(P_GUARD, sizeof P_GUARD, "%s/guard", W);
    snprintf(P_OFF, sizeof P_OFF, "%s/off", W);
    snprintf(P_KILL1, sizeof P_KILL1, "%s/kill1", W);
    snprintf(P_CLON, sizeof P_CLON, "%s/clienton", W);
    snprintf(P_LAST, sizeof P_LAST, "%s/lastphone", W);
    snprintf(P_CGUARD, sizeof P_CGUARD, "%s/cguard", W);
    snprintf(P_RELON, sizeof P_RELON, "%s/relon", W);
    snprintf(P_RREQ, sizeof P_RREQ, "%s/relreq", W);
    snprintf(P_RGUARD, sizeof P_RGUARD, "%s/rguard", W);
    snprintf(P_ROREQ, sizeof P_ROREQ, "%s/roreq", W);
    snprintf(P_RECV, sizeof P_RECV, "%s/recv", W);
    snprintf(P_SESS, sizeof P_SESS, "%s/sess", W);
    snprintf(P_LOCAL, sizeof P_LOCAL, "%s/localaddr", W);
    snprintf(P_PGON, sizeof P_PGON, "%s/pageon", W);
    snprintf(P_PGUARD, sizeof P_PGUARD, "%s/pguard", W);
    g_buf = calloc(1, BUFN);
    fill_identity();
    init_allowed();
    wlcp_test_api = (bt_api){ f_reg, f_dereg, f_respond, f_adv, f_send, f_frame, f_sdp_add, f_sdp_remove };
    wlcp_test_chan = g_threshold_chan;
    wlcp_test_chan_sym = g_threshold_chan;
    wlcp_test_real_logcv = (void *)fake_logcv;
    wlcp_test_real_ctor = (void *)fake_ctor;
    wlcp_test_bt_sym = g_buf + 0x2d5914;
    (void)b;
#ifdef WLCP_BTHOOK_BRIDGE
    wlcp_test_capi = (bt_capi){ f_sdpq, f_parse, f_rfopen, f_rfclose };
    wlcp_test_papi = (bt_papi){ f_cmadd, f_cmcreate, f_cmremove, f_cmdel, f_lock, f_unlock };
    if (!strncmp(c, "page_", 5)) return page_case(c) ? 2 : (printf("ok %s\n", c), 0);
    if (!strncmp(c, "client_", 7)) return client_case(c) ? 2 : (printf("ok %s\n", c), 0);
    if (!strncmp(c, "release_", 8)) return release_case(c) ? 2 : (printf("ok %s\n", c), 0);
    if (!strncmp(c, "reopen_", 7)) return reopen_case(c) ? 2 : (printf("ok %s\n", c), 0);
    if (!strncmp(c, "log_", 4)) return log_case(c) ? 2 : (printf("ok %s\n", c), 0);
    if (!strncmp(c, "localaddr_", 10)) {           /* the unit's own BD_ADDR to bt-local-addr (identity of the WL configs) */
        static const uint8_t lsb[6] = { 0x56, 0x34, 0x12, 0x00, 0x00, 0x02 };   /* 02:00:00:12:34:56, least significant byte first */
        const char *want = "02:00:00:12:34:56\n";
        char got[64] = "";
        struct stat st;
        int fd, n = 0;
        if (strcmp(c, "localaddr_zero") != 0) memcpy(g_buf + 0x2d5914 + 0x1b4c, lsb, 6);
        if (!strcmp(c, "localaddr_ff")) memset(g_buf + 0x2d5914 + 0x1b4c, 0xff, 6);
        if (!strcmp(c, "localaddr_mcast")) g_buf[0x2d5914 + 0x1b4c + 5] = 0x03;   /* 03:00:00:12:34:56: multicast bit set */
        if (!strcmp(c, "localaddr_l2a")) {                                     /* level 2a stays log only: no file */
            g_mode = "arm";
            start(); trigger();
            wait_log("level 2a done");
            CHECK(!exists(P_LOCAL) && !log_has("local address:"));
            printf("ok %s\n", c);
            return 0;
        }
        if (!strcmp(c, "localaddr_link")) {                                    /* a planted symlink: its target stays, a fresh 0600 file */
            char tgt[300];
            snprintf(tgt, sizeof tgt, "%s/la_target", W);
            fd = open(tgt, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd >= 0) { n = (int)write(fd, "keep\n", 5); close(fd); }
            CHECK(symlink(tgt, P_LOCAL) == 0);
            register_all();
            fd = open(tgt, O_RDONLY);
            if (fd >= 0) { n = (int)read(fd, got, sizeof got - 1); close(fd); got[n > 0 ? n : 0] = 0; }
            CHECK(!strcmp(got, "keep\n"));
            CHECK(lstat(P_LOCAL, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0777) == 0600);
            unlink(tgt);
            printf("ok %s\n", c);
            return 0;
        }
        if (!strcmp(c, "localaddr_fifo")) CHECK(mkfifo(P_LOCAL, 0644) == 0);    /* no hang; replaced by a regular file */
        if (!strcmp(c, "localaddr_dir")) {                                     /* cannot be written: one line, registration goes on */
            CHECK(mkdir(P_LOCAL, 0755) == 0);
            register_all();
            CHECK(log_has("could not be written") && g_ncalls == 3);
            rmdir(P_LOCAL);
            printf("ok %s\n", c);
            return 0;
        }
        if (!strcmp(c, "localaddr_same") || !strcmp(c, "localaddr_diff")) {
            fd = open(P_LOCAL, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd >= 0) { const char *x = !strcmp(c, "localaddr_same") ? want : "02:00:00:00:00:09\n"; n = (int)write(fd, x, strlen(x)); close(fd); }
        }
        register_all();
        fd = open(P_LOCAL, O_RDONLY);
        if (fd >= 0) { n = (int)read(fd, got, sizeof got - 1); close(fd); got[n > 0 ? n : 0] = 0; }
        if (!strcmp(c, "localaddr_zero") || !strcmp(c, "localaddr_ff")) {
            CHECK(log_has("local address: not set yet") && !exists(P_LOCAL));
        } else if (!strcmp(c, "localaddr_mcast")) {
            CHECK(!strcmp(got, "03:00:00:12:34:56\n") && log_has("unusual (multicast bit set"));
        } else {
            CHECK(!strcmp(got, want) && !log_has("unusual"));
            CHECK(stat(P_LOCAL, &st) == 0 && (st.st_mode & 0777) == (!strcmp(c, "localaddr_same") ? 0644 : 0600));
            CHECK(!strcmp(c, "localaddr_same") ? log_has("file up to date") && !log_has("stored for the WL identity")
                                                : log_has("stored for the WL identity"));
        }
        CHECK(!log_has("12:34:56") && !log_has("123456"));          /* the log never shows the address */
        CHECK(g_ncalls == 3);                                        /* registration goes on as before */
        printf("ok %s\n", c);
        return 0;
    }
#endif

    if (!strcmp(c, "preinit")) {                  /* interposers called before the constructor ran: forward, nothing else */
        call_logcv(0x11ed14);
        CHECK(wlcp_test_stat(11) == 0 && g_lc_calls == 1);
        fake_ctor(g_threshold_chan, NULL, 7, 0);
        CHECK(wlcp_ctor_impl(g_threshold_chan, NULL, 7, 0) == g_threshold_chan);
        CHECK(g_threshold_chan[0x38] == 7);        /* unarmed: threshold untouched */
        msleep(100);
        CHECK(g_ncalls == 0);
    } else if (!strcmp(c, "trig_wrong")) {         /* only the three return addresses wake the worker */
        static const uintptr_t bad[] = { 0x11ed10, 0x11ed18, 0x11ed13, 0x11ed15, 0x11edac, 0x11ee10, 0, 0x116e44, 0x11ed14 + 0x1000 };
        start();
        wait_log("register mode armed");
        for (i = 0; i < (int)(sizeof bad / sizeof bad[0]); i++) call_logcv(bad[i]);
        msleep(200);
        CHECK(g_lc_calls == (int)(sizeof bad / sizeof bad[0]));
        CHECK(wlcp_test_stat(11) == 0 && g_ncalls == 0 && !exists(P_GUARD) && !log_has("registering in"));
    } else if (!strcmp(c, "trig_a") || !strcmp(c, "trig_b") || !strcmp(c, "trig_c")) {
        uintptr_t ra = c[5] == 'a' ? 0x11ed14 : c[5] == 'b' ? 0x11edb0 : 0x11ee14;
        start();
        call_logcv(ra);
        CHECK(wlcp_test_stat(11) == (unsigned)(c[5] - 'a' + 1));
        wait_log("registered: RFCOMM channel 4");
        CHECK(calls_eq(3, "reg", "sdp_add", "sdp_add"));
    } else if (!strcmp(c, "trig_logmode")) {       /* log mode: the interposers stay passive even with the right address */
        setenv("WLCP_BTHOOK", "log", 1);
        wlcp_bthook_init();
        wait_log("identity ok (7 functions)");
        trigger();
        msleep(200);
        CHECK(wlcp_test_stat(11) == 0 && wlcp_test_stat(10) == 0 && g_ncalls == 0 && !exists(P_GUARD));
        CHECK(wlcp_ctor_impl(g_threshold_chan, NULL, 7, 0) == g_threshold_chan && g_threshold_chan[0x38] == 7);
    } else if (!strcmp(c, "thresh")) {
        uint8_t other[0x100] __attribute__((aligned(8)));
        start();
        wait_log("register mode armed");
        CHECK(wlcp_test_stat(10) == 1);
        CHECK(wlcp_ctor_impl(other, NULL, 7, 0) == other && other[0x38] == 7);                       /* another channel: untouched */
        CHECK(wlcp_ctor_impl(g_threshold_chan, NULL, 7, 0) == g_threshold_chan);
        CHECK(g_threshold_chan[0x38] == 1 && g_threshold_chan[0x39] == 0 && g_ctor_calls == 2);      /* the BTSERVICES channel: 1 */
        CHECK(wlcp_ctor_impl(g_threshold_chan, NULL, 0, 0) == g_threshold_chan && g_threshold_chan[0x38] == 0);   /* never raised */
    } else if (!strcmp(c, "thresh_restore")) {      /* F4: lowered for the start-up only, put back as soon as the trigger has fired */
        start();
        wait_log("register mode armed");
        CHECK(wlcp_ctor_impl(g_threshold_chan, NULL, 7, 0) == g_threshold_chan && g_threshold_chan[0x38] == 1);
        trigger();
        wait_log("registered: RFCOMM channel 4");
        wait_log("trace threshold of the BTSERVICES channel put back to 7");
        CHECK(g_threshold_chan[0x38] == 7 && g_threshold_chan[0x39] == 0);
        /* any other channel is never touched */
        CHECK(wlcp_ctor_impl(other_chan(), NULL, 7, 0) == other_chan() && other_chan()[0x38] == 7);
    } else if (!strcmp(c, "thresh_notrigger")) {     /* the trigger never comes: the worker gives up and puts the threshold back */
        wlcp_test_set_wait(200);
        start();
        wait_log("register mode armed");
        CHECK(wlcp_ctor_impl(g_threshold_chan, NULL, 7, 0) == g_threshold_chan && g_threshold_chan[0x38] == 1);
        wait_log("no start-up trigger within 200 ms, giving up");
        wait_log("trace threshold of the BTSERVICES channel put back to 7");
        CHECK(g_threshold_chan[0x38] == 7 && g_ncalls == 0);
    } else if (!strcmp(c, "thresh_exits")) {         /* kill switch, identity and registration failures after the trigger: threshold already back */
        start();
        wait_log("register mode armed");
        CHECK(wlcp_ctor_impl(g_threshold_chan, NULL, 7, 0) == g_threshold_chan && g_threshold_chan[0x38] == 1);
        { FILE *f = fopen(P_OFF, "w"); fclose(f); }
        trigger();
        wait_log("kill switch present");
        CHECK(g_threshold_chan[0x38] == 7 && g_ncalls == 0);
    } else if (!strcmp(c, "thresh_foreign")) {       /* somebody else changed the value meanwhile: not overwritten */
        start();
        wait_log("register mode armed");
        CHECK(wlcp_ctor_impl(g_threshold_chan, NULL, 7, 0) == g_threshold_chan && g_threshold_chan[0x38] == 1);
        g_threshold_chan[0x38] = 3;
        trigger();
        wait_log("left alone");
        CHECK(g_threshold_chan[0x38] == 3);
    } else if (!strcmp(c, "bad_site") || !strcmp(c, "bad_threshold_reader") || !strcmp(c, "bad_ctor_call") || !strcmp(c, "bad_builder")) {
        /* review F8: the three trigger call sites, the code that reads the threshold, the constructor call and the frame builder are part of the identity */
        uint32_t at = !strcmp(c, "bad_site") ? 0x11ed10 : !strcmp(c, "bad_threshold_reader") ? 0x11ecec : !strcmp(c, "bad_ctor_call") ? 0x11e698 : 0x20b28c;
        g_buf[at] ^= 1;
        start();
        CHECK(log_has("identity mismatch at 0x") && !log_has("armed") && wlcp_test_stat(10) == 0);
        trigger();
        msleep(100);
        CHECK(g_ncalls == 0 && wlcp_test_stat(11) == 0 && !exists(P_GUARD));
        CHECK(wlcp_ctor_impl(g_threshold_chan, NULL, 7, 0) == g_threshold_chan && g_threshold_chan[0x38] == 7);   /* never armed: no lowering */
    } else if (!strcmp(c, "bad_chan_sym")) {          /* the channel object is not where the table says (dlsym answer differs) */
        wlcp_test_chan_sym = NULL;
        start();
        CHECK(log_has("identity mismatch (the BTSERVICES channel object is not at 0x2c2ffc)") && wlcp_test_stat(10) == 0);
    } else if (!strcmp(c, "bad_text_reg")) {          /* a byte no window covers: the worker's whole-segment hash refuses before any btstack call */
        g_buf[0x150000] ^= 1;
        start();
        wait_log("register mode armed");
        trigger();
        wait_log("identity mismatch (text segment hash");
        msleep(50);
        CHECK(g_ncalls == 0 && !exists(P_GUARD) && !log_has("registered:"));
    } else if (!strcmp(c, "fds")) {                   /* review F7: descriptors 0, 1, 2 closed before the library starts */
        unsigned port = listen_on(0);
        int k, fds[5];
        wlcp_test_set_port(port);
        close(0); close(1); close(2);
        start();
        fds[0] = wlcp_test_fd(0); fds[1] = wlcp_test_fd(1); fds[2] = wlcp_test_fd(2); fds[3] = wlcp_test_wakefd(0); fds[4] = wlcp_test_wakefd(1);
        for (k = 0; k < 5; k++) CHECK(fds[k] > 2 && (fcntl(fds[k], F_GETFD) & FD_CLOEXEC));
        trigger();
        wait_log("registered: RFCOMM channel 4");
        open_channel();                                   /* the socket of the bridge too */
        for (k = 0; k < 3; k++) CHECK(fcntl(k, F_GETFD) == -1 || k == g_ls || k == g_cs);
    } else if (!strcmp(c, "real_missing_ctor") || !strcmp(c, "real_missing_logcv") || !strcmp(c, "real_self_logcv") || !strcmp(c, "real_self_ctor")) {
        /* review F5: an unresolvable real function, or an answer equal to our own interposer, is never used: the library constructor ends the
         * process (here: counts) before any channel is built; no recursion, no spin, nothing armed, no btstack call */
        if (!strcmp(c, "real_missing_ctor")) wlcp_test_real_ctor = NULL;
        else if (!strcmp(c, "real_missing_logcv")) wlcp_test_real_logcv = NULL;
        else if (!strcmp(c, "real_self_logcv")) wlcp_test_real_logcv = (void *)wlcp_logcv_impl;
        else wlcp_test_real_ctor = (void *)wlcp_ctor_impl;
        start();
        CHECK(wlcp_test_fatal() == 1 && log_has("FATAL: dlsym(RTLD_NEXT)"));
        CHECK(wlcp_test_stat(10) == 0 && !exists(P_GUARD) && g_ncalls == 0);
        if (!strcmp(c, "real_self_logcv") || !strcmp(c, "real_self_ctor")) CHECK(log_has("answered with the library's own interposer"));
        /* the interposers themselves must not recurse or spin when called anyway (the process would be gone; the host test goes on) */
        if (!strcmp(c, "real_missing_logcv") || !strcmp(c, "real_self_logcv")) {
            CHECK(wlcp_logcv_impl(0x11ed14, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12) == 0 && g_lc_calls == 0);       /* no real logCV: returns 0, calls nobody */
            CHECK(wlcp_test_fatal() == 1);
        } else {
            CHECK(wlcp_ctor_impl(g_threshold_chan, NULL, 7, 0) == g_threshold_chan && g_ctor_calls == 0 && wlcp_test_fatal() == 2);
            CHECK(g_threshold_chan[0x38] != 1);                                                                     /* nothing armed, nothing lowered */
        }
        msleep(100);
        CHECK(g_ncalls == 0 && wlcp_test_stat(11) == 0);
#ifdef WLCP_BTHOOK_BRIDGE
    } else if (!strcmp(c, "bridge_noreal") || !strcmp(c, "bridge_noreal_kill") || !strcmp(c, "bridge_noreal_off")) {
        /* review B-S7 (libwlcp_bthook_bridge.so): neither real symbol and no self answer = a process without libiplcommon: no fatal, passive,
         * variables removed, one log line (none with the kill switch or without a mode) */
        wlcp_test_real_ctor = NULL;
        wlcp_test_real_logcv = NULL;
        if (!strcmp(c, "bridge_noreal_kill")) { int f = open(P_KILL1, O_WRONLY | O_CREAT, 0644); if (f >= 0) close(f); }
        if (!strcmp(c, "bridge_noreal_off")) g_mode = "off";
        start();
        msleep(100);
        CHECK(wlcp_test_fatal() == 0 && wlcp_test_stat(10) == 0 && wlcp_test_stat(11) == 0 && g_ncalls == 0 && !exists(P_GUARD) && !exists(P_OFF));
        CHECK(getenv("WLCP_BTHOOK") == NULL && getenv("LD_PRELOAD") == NULL);
        if (!strcmp(c, "bridge_noreal")) CHECK(log_has("no tracing library in this process, staying passive") && !log_has("FATAL"));
        else CHECK(!exists(P_LOG));
    } else if (!strcmp(c, "bridge_kill_fwd")) {      /* kill switch with both real symbols: passive, but forwarding is resolved and works */
        int f = open(P_KILL1, O_WRONLY | O_CREAT, 0644);
        if (f >= 0) close(f);
        start();
        CHECK(wlcp_test_fatal() == 0 && !exists(P_LOG));
        (void)wlcp_logcv_impl(0x11ed14, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12);
        CHECK(g_lc_calls == 1 && wlcp_ctor_impl(g_threshold_chan, NULL, 7, 0) == g_threshold_chan && g_ctor_calls == 1 && g_threshold_chan[0x38] != 1);
        msleep(100);
        CHECK(g_ncalls == 0 && wlcp_test_stat(11) == 0);
#endif
    } else if (!strcmp(c, "happy")) {
        register_all();
        CHECK(calls_eq(3, "reg", "sdp_add", "sdp_add"));
        CHECK(g_guard_during_reg && !exists(P_GUARD) && !exists(P_OFF));
        CHECK(g_cb_seen && g_frame_seen == 0x13ab && g_prio_seen == 0 && g_cred_seen == 7 && g_svc_zero && g_chan_zero);
        CHECK(wlcp_test_svc_mem()[0] == 4);
        CHECK(log_has("text segment hash ok"));
        check_records();
        /* a second trigger changes nothing */
        trigger();
        msleep(100);
        CHECK(g_ncalls == 3);
    } else if (!strcmp(c, "id5")) {
        id_ret = 5;
        start(); trigger();
        wait_log("registered: RFCOMM channel 5");       /* after a chip reset the stack gave 5 (car 2026-12-23): used, and told to the phone */
        CHECK(calls_eq(3, "reg", "sdp_add", "sdp_add") && !exists(P_GUARD));
        CHECK(g_sdp[0].val[1][13] == 5 && wlcp_test_svc_mem()[0] == 5);
    } else if (!strcmp(c, "id_bad")) {
        id_ret = 31;
        start(); trigger();
        wait_log("RF_DeregisterServerChannel rc=0");
        wait_log("is not a server channel");
        msleep(50);
        CHECK(calls_eq(2, "reg", "dereg"));
        CHECK(!exists(P_GUARD) && !log_has("registered:"));
    } else if (!strcmp(c, "reg_fail")) {
        rc_reg = 1;
        start(); trigger();
        wait_log("RF_RegisterServerChannel rc=1");
        msleep(100);
        CHECK(calls_eq(1, "reg") && !exists(P_GUARD));
    } else if (!strcmp(c, "sdp1_fail")) {
        rc_sdp1 = 0x12;
        start(); trigger();
        wait_log("rollback: RF_DeregisterServerChannel");
        msleep(50);
        CHECK(calls_eq(4, "reg", "sdp_add", "sdp_rm1", "dereg") && !exists(P_GUARD) && !log_has("registered:"));
    } else if (!strcmp(c, "sdp2_fail")) {
        rc_sdp2 = 0x12;
        start(); trigger();
        wait_log("rollback: RF_DeregisterServerChannel");
        msleep(50);
        CHECK(calls_eq(6, "reg", "sdp_add", "sdp_add", "sdp_rm2", "sdp_rm1", "dereg") && !exists(P_GUARD) && !log_has("registered:"));
    } else if (!strcmp(c, "dereg_fail")) {         /* rollback that fails is logged, guard still removed, channel stays (callback is permanent) */
        id_ret = 31; rc_dereg = 0xb;
        start(); trigger();
        wait_log("channel stays registered");
        msleep(50);
        CHECK(!exists(P_GUARD));
    } else if (!strcmp(c, "guard_exists")) {       /* the guard was made by run_test.sh before this process */
        start();
        CHECK(exists(P_OFF) && exists(P_GUARD));
        CHECK(log_has("guard marker") && !log_has("armed"));
        trigger();
        msleep(200);
        CHECK(g_ncalls == 0 && wlcp_test_stat(10) == 0 && wlcp_test_stat(11) == 0);
        CHECK(wlcp_ctor_impl(g_threshold_chan, NULL, 7, 0) == g_threshold_chan && g_threshold_chan[0x38] == 7);
    } else if (!strcmp(c, "kill")) {                  /* kill1 or off made by run_test.sh: nothing at all */
        start();
        CHECK(!exists(P_LOG) && !exists(P_GUARD));
        trigger();
        msleep(200);
        CHECK(g_ncalls == 0 && wlcp_test_stat(10) == 0 && wlcp_test_stat(11) == 0);
    } else if (!strcmp(c, "late_kill")) {            /* kill switch appears between arming and the delayed registration */
        FILE *f;
        start();
        wait_log("register mode armed");
        f = fopen(P_OFF, "w"); fclose(f);
        trigger();
        wait_log("kill switch present");
        msleep(50);
        CHECK(g_ncalls == 0 && !exists(P_GUARD));
    } else if (!strcmp(c, "bad_identity")) {
        g_buf[0x27708c] ^= 1;                        /* RF_FrameSize (register-only table) */
        start();
        CHECK(log_has("identity mismatch at 0x27708c (RF_FrameSize)"));
        CHECK(wlcp_test_stat(10) == 0);
        trigger();
        msleep(200);
        CHECK(g_ncalls == 0 && wlcp_test_stat(11) == 0 && !exists(P_GUARD));
    } else if (!strcmp(c, "bad_identity_base")) {
        g_buf[0x277a30] ^= 1;
        start();
        CHECK(log_has("identity mismatch at 0x277a30 (RF_RegisterServerChannel)") && wlcp_test_stat(10) == 0);
    } else if (!strcmp(c, "callback")) {            /* event sequence and credit accounting, daemon behind the channel (level 2c) */
        unsigned port = listen_on(0);
        uint8_t d[10] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 }, got[10];
        wlcp_test_set_port(port);
        register_all();
        cb(1, 0, NULL, 0, NULL);                      /* OPEN_IND: the worker reaches the daemon first, then accepts (review F6) */
        accept_client();
        wait_call("respond1");
        CHECK(g_ncalls == 4);
        cb(1, 0, NULL, 0, NULL);                      /* second indication while pending: refused at once */
        CHECK(strcmp(g_calls[4], "respond0") == 0);
        cb(3, 0, NULL, 0, NULL);                      /* CLOSE_IND: ignored */
        cb(2, 0, NULL, 0, NULL);                      /* OPEN */
        CHECK(wlcp_test_stat(8) == 1);
        cb(1, 0, NULL, 0, NULL);                      /* indication while open: refused */
        CHECK(strcmp(g_calls[5], "respond0") == 0);
        wait_stat(9, 1);
        for (i = 0; i < 5; i++) cb(5, 0, d, 10, NULL);
        CHECK(count_calls("adv1") == 5 && wlcp_test_stat(7) == 5);      /* credit advanced once per DATA_IND, before anything else */
        CHECK(read_exact(10, got, 2000) == 10 && memcmp(got, d, 10) == 0);
        rc_adv = 0x12;
        cb(5, 0, d, 10, NULL);
        CHECK(count_calls("adv1") == 6 && log_has("RF_AdvanceCredit rc=18"));
        cb(4, 5, NULL, 0, NULL);                      /* CLOSED: channel is simply closed, no btstack call from us */
        CHECK(wlcp_test_stat(8) == 0);
        CHECK(count_calls("send") == 0 && count_calls("dereg") == 0);
        close(g_cs); g_cs = -1;
        cb(1, 0, NULL, 0, NULL);                      /* a new connection is accepted again, through a new daemon connection */
        accept_client();
        for (i = 0; i < 400 && count_calls("respond1") < 2; i++) msleep(10);
        CHECK(count_calls("respond1") == 2);
        CHECK(log_has("rfcomm closed, reason 5"));
    } else if (!strcmp(c, "reject_no_daemon")) {    /* review F6: no daemon behind the channel: the phone's open is refused, never accepted and dropped */
        unsigned port = listen_on(0);
        wlcp_test_set_port(1);                        /* nothing listens there */
        register_all();
        cb(1, 0, NULL, 0, NULL);
        wait_call("respond0");
        wait_log("refused, no daemon on 127.0.0.1:1");
        CHECK(count_calls("respond1") == 0 && wlcp_test_stat(8) == 0 && wlcp_test_stat(9) == 0);
        wlcp_test_set_port(port);                     /* the daemon is there now: the next phone connection is accepted */
        cb(1, 0, NULL, 0, NULL);
        accept_client();
        wait_call("respond1");
        cb(2, 0, NULL, 0, NULL);
        CHECK(wlcp_test_stat(8) == 1);
    } else if (!strcmp(c, "refuse_new_request")) {  /* the new request keeps its pending state: accepted, its daemon connection stays */
        struct pollfd pf;
        g_again_port = listen_on(0);
        wlcp_test_set_port(1);
        register_all();
        g_refuse_hook = drop_and_ask_again;
        cb(1, 0, NULL, 0, NULL);
        accept_client();
        wait_call("respond1");
        msleep(200);
        pf.fd = g_cs; pf.events = POLLIN; pf.revents = 0;
        CHECK(poll(&pf, 1, 0) == 0 && !log_has("daemon socket closed"));    /* the worker did not take it for a closed channel */
        cb(1, 0, NULL, 0, NULL);
        CHECK(count_calls("respond0") == 2 && count_calls("respond1") == 1);     /* still pending: another request is refused as busy */
        cb(2, 0, NULL, 0, NULL);
        wait_stat(9, 1);
    } else if (!strcmp(c, "l2b_reject") || !strcmp(c, "l2b_allow")) {   /* level 2b: registration only, no daemon traffic */
        unsigned port = listen_on(0);
        struct pollfd pf = { g_ls, POLLIN, 0 };
        uint8_t d[10] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 };
        int allow = !strcmp(c, "l2b_allow");
        g_mode = "register";
        wlcp_test_set_port(port);
        register_all();
        CHECK(calls_eq(3, "reg", "sdp_add", "sdp_add"));
        wait_log("level 2b done: registered");
        CHECK(log_has(allow ? "ACCEPTED (config marker" : "will be refused"));
        cb(1, 0, NULL, 0, NULL);
        if (!allow) {
            CHECK(strcmp(g_calls[3], "respond0") == 0 && log_has("refused (no daemon behind this level"));
            CHECK(wlcp_test_stat(8) == 0);
        } else {
            CHECK(strcmp(g_calls[3], "respond1") == 0);
            cb(2, 0, NULL, 0, NULL);
            for (i = 0; i < 3; i++) cb(5, 0, d, 10, NULL);
            CHECK(wlcp_test_stat(8) == 1 && count_calls("adv1") == 3 && wlcp_test_stat(2) == 3);       /* credits advanced, data dropped and counted */
        }
        CHECK(poll(&pf, 1, 400) == 0);                /* level 2b never connects to the daemon */
        CHECK(wlcp_test_stat(9) == 0 && count_calls("send") == 0);
    } else if (!strcmp(c, "l2a_arm")) {             /* level 2a: interposers, trigger, identity; no btstack call at all */
        g_mode = "arm";
        start();
        wait_log("level 2a arm");
        CHECK(wlcp_ctor_impl(g_threshold_chan, NULL, 7, 0) == g_threshold_chan && g_threshold_chan[0x38] == 1);
        trigger();
        wait_log("level 2a done");
        CHECK(log_has("text segment hash ok") && log_has("nothing is registered"));
        wait_log("trace threshold of the BTSERVICES channel put back to 7");
        CHECK(g_threshold_chan[0x38] == 7 && g_ncalls == 0 && !exists(P_GUARD));
        CHECK(!log_has("registering"));
    } else if (!strcmp(c, "env_cleared")) {         /* review F13: the preload variables do not reach children of btstack */
        start();
        CHECK(getenv("WLCP_BTHOOK") == NULL && getenv("LD_PRELOAD") == NULL);
    } else if (!strcmp(c, "ring_reset")) {          /* review F12: a reset of the ring while the worker is inside send() is not undone by its advance */
        unsigned port = listen_on(0);
        uint8_t d[10] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 };
        wlcp_test_set_port(port);
        register_all();
        open_channel();
        wlcp_test_pump_hook = reset_hook;
        cb(5, 0, d, 10, NULL);
        for (i = 0; i < 400 && !g_hook_ran; i++) msleep(10);
        CHECK(g_hook_ran);
        msleep(100);
        CHECK(wlcp_test_stat(13) == 0);               /* head - tail: the old code left tail ahead of head, a huge number */
        wlcp_test_pump_hook = NULL;
    } else if (!strcmp(c, "open_locked")) {          /* g_open / g_pend change only under g_mx, all of an event at once */
        wlcp_test_set_port(listen_on(0));
        register_all();
        cb_locked(1, 0, 1);
        accept_client();
        wait_call("respond1");
        cb_locked(2, 1, 2);
        wait_stat(9, 1);
        cb_locked(4, 2, 0);
    } else if (!strcmp(c, "bridge")) {
        unsigned port = listen_on(0);
        uint8_t in[400], pat[400], got[400];
        unsigned n, k;
        wlcp_test_set_port(port);
        frame = 23;                                   /* smallest frame the stack accepts: a pool of 4 holds 92 bytes */
        register_all();
        open_channel();
        wait_log("daemon reachable");
        /* RFCOMM -> daemon: raw, concatenated, order kept */
        for (i = 0; i < 3; i++) { memset(in, 'a' + i, 50); cb(5, 0, in, 50, NULL); }
        n = read_exact(150, got, 2000);
        CHECK(n == 150 && got[0] == 'a' && got[49] == 'a' && got[50] == 'b' && got[149] == 'c');
        CHECK(wlcp_test_stat(0) == 3 && wlcp_test_stat(1) == 150 && count_calls("adv1") == 3);
        /* daemon -> RFCOMM: 200 bytes, packets of at most 23 bytes, only 4 in flight until PACKET_HANDLED */
        for (i = 0; i < 200; i++) pat[i] = (uint8_t)i;
        CHECK(write(g_cs, pat, 200) == 200);
        wait_stat(4, 4);
        msleep(300);                                  /* back-pressure: no fifth packet while the four are not handled */
        CHECK(g_nsent == 4 && wlcp_test_stat(4) == 4);
        for (i = 0; i < 4; i++) CHECK(g_sent[i].len == 23 && (g_sent[i].flags_at_send & 1));
        {
            uint8_t *pk0 = g_sent[0].pkt;
            CHECK(pk0[0xe] & 1);                      /* INUSE stays set until PACKET_HANDLED */
            handle_pkt(0);
            CHECK(!(pk0[0xe] & 1));
        }
        wait_stat(4, 5);
        msleep(100);
        CHECK(g_nsent == 5);                          /* exactly one more: one packet was handed back */
        /* hand back the packets one by one until all 200 bytes have gone through */
        for (k = 0; k < 400; k++) {
            unsigned total = 0;
            for (i = 0; i < g_nsent; i++) total += g_sent[i].len;
            if (total >= 200) break;
            for (i = 0; i < g_nsent; i++) if (!g_sent[i].handled && (((uint8_t *)g_sent[i].pkt)[0xe] & 1)) { handle_pkt(i); break; }
            msleep(20);
        }
        {
            unsigned total = 0, off = 0;
            for (i = 0; i < g_nsent; i++) { CHECK(g_sent[i].len <= 23); CHECK(off + g_sent[i].len <= 200 && memcmp(g_sent[i].data, pat + off, g_sent[i].len) == 0); off += g_sent[i].len; total += g_sent[i].len; }
            CHECK(total == 200);
        }
        CHECK(wlcp_test_stat(5) == 200 && wlcp_test_stat(6) == 0);
    } else if (!strcmp(c, "send_fail")) {            /* RF_SendData not queuing (rc != 2): packet is returned to the pool, error counted */
        unsigned port = listen_on(0);
        uint8_t pat[100];
        wlcp_test_set_port(port);
        rc_send = 0x12;
        register_all();
        open_channel();
        memset(pat, 7, sizeof pat);
        CHECK(write(g_cs, pat, 100) == 100);
        wait_stat(6, 1);
        msleep(100);
        CHECK(wlcp_test_stat(4) == 0 && g_nsent >= 1);
        CHECK(!(((uint8_t *)g_sent[0].pkt)[0xe] & 1));       /* INUSE cleared again */
    } else if (!strcmp(c, "bridge_down")) {          /* daemon disappears: data dropped, channel stays up; daemon back: bridge resumes */
        unsigned port = listen_on(0);
        uint8_t d[10] = { 9, 9, 9, 9, 9, 9, 9, 9, 9, 9 }, got[10];
        wlcp_test_set_port(port);
        register_all();
        open_channel();
        cb(5, 0, d, 10, NULL);
        CHECK(read_exact(10, got, 2000) == 10);
        close(g_cs); g_cs = -1; close(g_ls); g_ls = -1;
        wait_log("daemon socket closed");
        CHECK(wlcp_test_stat(9) == 0);
        for (i = 0; i < 3; i++) cb(5, 0, d, 10, NULL);
        CHECK(wlcp_test_stat(2) >= 3 && wlcp_test_stat(8) == 1);      /* dropped, counted, channel still open */
        CHECK(count_calls("adv1") == 4 && count_calls("dereg") == 0);
        listen_on(port);
        accept_client();
        wait_stat(9, 1);
        cb(5, 0, d, 10, NULL);
        CHECK(read_exact(10, got, 2000) == 10 && memcmp(got, d, 10) == 0);
    } else if (!strcmp(c, "bridge_close")) {         /* RFCOMM closed: the daemon socket is closed too */
        unsigned port = listen_on(0);
        char x;
        wlcp_test_set_port(port);
        register_all();
        open_channel();
        cb(4, 3, NULL, 0, NULL);
        CHECK(read_exact(1, (uint8_t *)&x, 2000) == 0);          /* EOF */
        msleep(50);
        CHECK(wlcp_test_stat(9) == 0 && log_has("daemon socket closed (rfcomm closed)"));
    } else if (!strcmp(c, "pkt_layout")) {          /* F1: the stack writes what the binary says into every packet; nothing outside 0x64 bytes, canaries intact */
        unsigned port = listen_on(0);
        uint8_t pat[1000];
        unsigned round, k, total = 0;
        wlcp_test_set_port(port);
        register_all();
        open_channel();
        for (i = 0; i < (int)sizeof pat; i++) pat[i] = (uint8_t)(i * 7);
        for (round = 0; round < 2; round++) {            /* round 0: 100 byte frames (3 byte RFCOMM header), round 1: 200 byte frames (4 byte header) */
            unsigned want, fsz = round == 0 ? 100u : 200u, base = (unsigned)g_nsent;
            frame = fsz;
            want = base + 4;
            CHECK(write(g_cs, pat, 4 * fsz) == (ssize_t)(4 * fsz));       /* four packets in flight at once, queued back to back */
            for (k = 0; k < 400 && (unsigned)g_nsent < want; k++) msleep(10);
            CHECK((unsigned)g_nsent == want);
            check_pool("four packets in flight");
            for (k = base; k < want; k++) { CHECK(g_sent[k].len == fsz); total += g_sent[k].len; }
            for (k = base; k < want; k++) { handle_pkt((int)k); check_pool("after event 6"); }
            msleep(30);
        }
        /* reuse: a packet that went through the pool before starts from zero again (nothing of the previous node, flags or tail pointer) */
        frame = 64;
        CHECK(write(g_cs, pat, 128) == 128);
        for (k = 0; k < 400 && g_nsent < 10; k++) msleep(10);
        CHECK(g_nsent >= 10);
        check_pool("reuse");
        CHECK(total == 1200 && !log_has("pool overwritten"));
        CHECK(wlcp_test_pkt_size() >= 0x64);
    } else {
        return 2;
    }
    printf("ok %s\n", c);
    return 0;
}
