/* SPDX-License-Identifier: GPL-3.0-or-later
 * Host tests of the route guidance mailbox (wlcp_rg.h): synthetic 0x5201/0x5202/0x5204 into the RGI1 snapshot, the RGM1
 * envelope as the rg bridge checks it, atomic writes, heartbeat, the end of a session (route state 0 once, then only
 * latest.bin removed), the ring limit, rejected messages and the diagnostic sample switch.
 *   test_rg [step dir]   with a directory: the mailbox of the consumer scenario is also copied there as step-N.bin (N = 0..),
 *                        for the semantic check through the rg bridge's MailboxReader + LiveModel (tests/TestWlRg.java). */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../iap2_msg.h"
#include "../wlcp_conf.h"
#include "../wlcp_log.h"
#include "../wlcp_rg.h"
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

static char g_dir[128], g_steps[300];
static int g_step;
static const char *P(const char *name)
{
    static char b[4][300];
    static int k;
    k = (k + 1) & 3;
    snprintf(b[k], sizeof b[k], "%s/%s", g_dir, name);
    return b[k];
}
static int exists(const char *p) { return access(p, F_OK) == 0; }
static long fsize(const char *p)
{
    struct stat st;
    return stat(p, &st) ? -1 : (long)st.st_size;
}
static char *slurp(const char *path)
{
    FILE *f = fopen(path, "rb");
    long n;
    char *b;
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc((size_t)n + 1);
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n)
        n = 0;
    if (b)
        b[n] = 0;
    fclose(f);
    return b;
}
static int file_has(const char *path, const char *needle)
{
    char *b = slurp(path);
    int r = b && strstr(b, needle) != NULL;
    free(b);
    return r;
}
static void put(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    if (f) {
        fputs(text, f);
        fclose(f);
    }
}
static void copy_step(const wlcp_rg *g)
{
    char dst[400];
    char *b;
    FILE *f;
    long n = fsize(g->path);
    if (!g_steps[0] || n <= 0)
        return;
    b = malloc((size_t)n);
    f = fopen(g->path, "rb");
    if (!b || !f || fread(b, 1, (size_t)n, f) != (size_t)n) {
        g_fail++;
        printf("  FAIL step %d not copied\n", g_step);
    } else {
        FILE *o;
        snprintf(dst, sizeof dst, "%s/step-%d.bin", g_steps, g_step);
        o = fopen(dst, "wb");
        if (!o || fwrite(b, 1, (size_t)n, o) != (size_t)n)
            g_fail++;
        if (o)
            fclose(o);
    }
    if (f)
        fclose(f);
    free(b);
    g_step++;
}

static void conf(wlcp_conf *c)
{
    wlcp_conf_defaults(c);
    snprintf(c->rg_mailbox_path, sizeof c->rg_mailbox_path, "%s", P("wl-rg/latest.bin"));
    snprintf(c->rg_sample_flag, sizeof c->rg_sample_flag, "%s", P("RG_SAMPLE_ON"));
    snprintf(c->rg_sample_path, sizeof c->rg_sample_path, "%s", P("rg-sample.txt"));
}

/* ---- synthetic iAP2 route guidance (parameters only, as the session hands them over) ---- */
typedef struct {
    uint8_t b[2400];
    int n;
    iap2_wr w;
} msg;
static void m_begin(msg *m, uint16_t id, uint16_t comp)
{
    iap2_wr_init(&m->w, m->b, sizeof m->b);
    iap2_wr_msg_begin(&m->w, id);
    if (comp != 0xFFFF)
        iap2_wr_param_u16(&m->w, 0, comp);
}
static void m_u64(msg *m, uint16_t key, uint64_t v)
{
    uint8_t x[8];
    int i;
    for (i = 0; i < 8; i++)
        x[i] = (uint8_t)(v >> (56 - 8 * i));
    iap2_wr_param(&m->w, key, x, 8);
}
static void m_s16(msg *m, uint16_t key, int v) { iap2_wr_param_u16(&m->w, key, (uint16_t)(int16_t)v); }
/* hands the parameters (after the 6-byte message header) to the mailbox */
static void m_send(wlcp_rg *g, msg *m, uint32_t now)
{
    m->n = iap2_wr_msg_end(&m->w);
    if (m->n < IAP2_MSG_HDR) {
        g_fail++;
        printf("  FAIL message build\n");
        return;
    }
    wlcp_rg_message(g, (uint16_t)(m->b[4] << 8 | m->b[5]), m->b + IAP2_MSG_HDR, (size_t)m->n - IAP2_MSG_HDR, now);
}
static void route(wlcp_rg *g, uint16_t comp, int state, int index, long dist, long rem_m, long rem_s, const char *road, int lanes,
                  uint32_t now)
{
    msg m;
    m_begin(&m, 0x5201, comp);
    if (state >= 0)
        iap2_wr_param_u8(&m.w, 1, (uint8_t)state);
    if (road)
        iap2_wr_param_str(&m.w, 3, road);
    if (rem_s >= 0)
        m_u64(&m, 6, (uint64_t)rem_s);
    if (rem_m >= 0)
        iap2_wr_param_u32(&m.w, 7, (uint32_t)rem_m);
    if (dist >= 0)
        iap2_wr_param_u32(&m.w, 10, (uint32_t)dist);
    if (index > 0)
        iap2_wr_param_u16(&m.w, 13, (uint16_t)index);
    if (lanes >= 0) {
        iap2_wr_param_u16(&m.w, 16, (uint16_t)index);
        iap2_wr_param_u8(&m.w, 18, (uint8_t)lanes);
    }
    iap2_wr_param_str(&m.w, 19, "Apple Maps");
    m_send(g, &m, now);
}
static void maneuver(wlcp_rg *g, uint16_t comp, int index, int type, int side, int junction, int angle, int has_angle, uint32_t now)
{
    msg m;
    m_begin(&m, 0x5202, comp);
    iap2_wr_param_u16(&m.w, 1, (uint16_t)index);
    iap2_wr_param_str(&m.w, 2, "Turn here");
    iap2_wr_param_u8(&m.w, 3, (uint8_t)type);
    iap2_wr_param_u8(&m.w, 8, (uint8_t)side);
    iap2_wr_param_u8(&m.w, 9, (uint8_t)junction);
    if (has_angle)
        m_s16(&m, 11, angle);
    m_send(g, &m, now);
}
/* lane guidance: lane 0 left (-90), lane 1 straight (0, preferred and highlighted) */
static void lanes(wlcp_rg *g, uint16_t comp, int index, uint32_t now)
{
    msg m;
    m_begin(&m, 0x5204, comp);
    iap2_wr_param_u16(&m.w, 1, (uint16_t)index);
    iap2_wr_group_begin(&m.w, 2);
    iap2_wr_param_u16(&m.w, 0, 0);
    iap2_wr_param_u8(&m.w, 1, 0);
    m_s16(&m, 2, -90);
    iap2_wr_group_end(&m.w);
    iap2_wr_group_begin(&m.w, 2);
    iap2_wr_param_u16(&m.w, 0, 1);
    iap2_wr_param_u8(&m.w, 1, 2);
    m_s16(&m, 2, 0);
    m_s16(&m, 3, 0);
    iap2_wr_group_end(&m.w);
    m_send(g, &m, now);
}

static wlcp_rg g_rg;
static mbox g_mb, g_mb2;

/* the scenario the Java consumer check reads (step files), checked here at the envelope level */
static void test_scenario(void)
{
    wlcp_conf c;
    wlcp_rg *g = &g_rg;
    uint32_t t = 1000;
    const uint8_t *d;
    unsigned n;
    printf("mailbox scenario (consumer steps)\n");
    conf(&c);
    wlcp_rg_init(g, &c);
    CHECK(wlcp_rg_enabled(g) && !exists(P("wl-rg")));
    put(P("RG_SAMPLE_ON"), "");
    CHECK(wlcp_rg_begin(g, t) == 0);
    /* step 0: the empty baseline, written at once, directory made */
    CHECK(exists(P("wl-rg")) && !exists(P("wl-rg/latest.bin.tmp")));
    CHECK(mb_load(g->path, &g_mb) == 0 && g_mb.seq == 0 && g_mb.count == 0 && g_mb.serial == 1 && g_mb.kind == 1 && g_mb.session);
    copy_step(g);
    /* step 1: state 1, left turn (type 1) at index 1, the route with 250 m, 12000 m / 900 s left */
    t += 1000;
    route(g, 3, 1, -1, -1, -1, -1, NULL, -1, t);
    maneuver(g, 3, 1, 1, 0, 0, 0, 0, t);
    route(g, 3, 1, 1, 250, 12000, 900, NULL, -1, t);
    CHECK(wlcp_rg_poll(g, t) >= 0);
    CHECK(mb_load(g->path, &g_mb) == 0 && g_mb.seq == 3 && g_mb.count == 3 && g_mb.id[0] == 0x5201 && g_mb.id[1] == 0x5202 &&
          g_mb.id[2] == 0x5201);
    CHECK(mb_comp(&g_mb, 0) == 16 && mb_comp(&g_mb, 1) == 16 && mb_comp(&g_mb, 2) == 16); /* our 3 shown as the wired 16 */
    CHECK(mb_param(&g_mb, 2, 10, &d, &n) && n == 4 && d[2] == 0 && d[3] == 250);
    CHECK(mb_param(&g_mb, 1, 2, &d, &n) && n == 10 && !memcmp(d, "Turn here", 10)); /* everything else as the phone sent it */
    copy_step(g);
    /* step 2: 120 m */
    t += 1000;
    route(g, 3, 1, 1, 120, 11870, 890, NULL, -1, t);
    wlcp_rg_poll(g, t);
    copy_step(g);
    /* step 3: heartbeat only */
    t += 500;
    wlcp_rg_poll(g, t);
    CHECK(mb_load(g->path, &g_mb2) == 0 && g_mb2.seq == 4);
    copy_step(g);
    /* step 4: right turn (type 2) at index 2, 300 m, road name */
    t += 100;
    maneuver(g, 3, 2, 2, 0, 0, 0, 0, t);
    route(g, 3, 1, 2, 300, 11500, 860, "Main Street", -1, t);
    wlcp_rg_poll(g, t);
    copy_step(g);
    /* step 5: lane guidance for index 2 (left lane, straight lane preferred), shown */
    t += 1000;
    lanes(g, 3, 2, t);
    route(g, 3, 1, 2, 200, 11400, 850, "Main Street", 1, t);
    wlcp_rg_poll(g, t);
    CHECK(mb_load(g->path, &g_mb) == 0 && g_mb.id[g_mb.count - 2] == 0x5204 && mb_comp(&g_mb, (int)g_mb.count - 2) == 16);
    copy_step(g);
    /* step 6: roundabout (type 30, junction 1, right-hand traffic, exit angle 90) at index 3, 80 m */
    t += 1000;
    maneuver(g, 3, 3, 30, 0, 1, 90, 1, t);
    route(g, 3, 1, 3, 80, 11000, 800, "Main Street", 0, t);
    wlcp_rg_poll(g, t);
    copy_step(g);
    /* step 7: the session link closes: route state 0 once */
    t += 1000;
    wlcp_rg_end(g, t);
    CHECK(mb_load(g->path, &g_mb) == 0 && g_mb.id[g_mb.count - 1] == 0x5201 && mb_comp(&g_mb, (int)g_mb.count - 1) == 16 &&
          mb_param(&g_mb, (int)g_mb.count - 1, 1, &d, &n) && n == 1 && d[0] == 0);
    copy_step(g);
    wlcp_rg_poll(g, t + WLCP_RG_END_LINGER_MS);
    CHECK(!exists(g->path));
    unlink(P("RG_SAMPLE_ON"));
}

static void test_mailbox(void)
{
    wlcp_conf c;
    wlcp_rg *g = &g_rg;
    uint32_t t = 50000, ser;
    uint64_t nonce;
    int i;
    char *lg;
    uint8_t big[2100];
    printf("mailbox rules\n");
    conf(&c);
    /* off: empty path */
    c.rg_mailbox_path[0] = 0;
    wlcp_rg_init(g, &c);
    CHECK(!wlcp_rg_enabled(g) && wlcp_rg_begin(g, t) == -1 && wlcp_rg_poll(g, t) == -1);
    route(g, 3, 1, 1, 10, -1, -1, NULL, -1, t);
    wlcp_rg_end(g, t);
    CHECK(!exists(P("wl-rg/latest.bin")));

    conf(&c);
    wlcp_rg_init(g, &c);
    mkdir(P("wl-rg"), 0755);
    put(P("wl-rg/adapter-status.txt"), "consumer\n");
    put(P("wl-rg/latest.bin"), "stale from an earlier run");
    wlcp_rg_startup_clean(g);
    CHECK(!exists(P("wl-rg/latest.bin")) && file_has(P("wl-rg/adapter-status.txt"), "consumer"));
    CHECK(wlcp_rg_begin(g, t) == 0 && mb_load(g->path, &g_mb) == 0);
    ser = g_mb.serial;
    nonce = g_mb.nonce;
    CHECK(wlcp_rg_begin(g, t) == 0 && mb_load(g->path, &g_mb) == 0 && g_mb.serial == ser); /* a second 0x5200: no new session */

    /* heartbeat: nothing before 500 ms, then the same RGI1 bytes with the next serial */
    CHECK(wlcp_rg_poll(g, t + 100) == 400 && mb_load(g->path, &g_mb) == 0 && g_mb.serial == ser);
    CHECK(wlcp_rg_poll(g, t + 500) == 500 && mb_load(g->path, &g_mb2) == 0 && g_mb2.serial == ser + 1 &&
          g_mb2.n == g_mb.n && !memcmp(g_mb2.buf + 32, g_mb.buf + 32, g_mb.n - 32));
    t += 500;

    /* rejected: another component, no component, malformed TLVs, too large; 0x5204 without a component list = taken */
    route(g, 5, 1, 1, 10, -1, -1, NULL, -1, t);
    {
        msg m;
        m_begin(&m, 0x5201, 0xFFFF);
        iap2_wr_param_u8(&m.w, 1, 1);
        m_send(g, &m, t);
    }
    {
        uint8_t bad[6] = {0, 9, 0, 0, 0, 3}; /* length 9 in a 6-byte list */
        wlcp_rg_message(g, 0x5201, bad, sizeof bad, t);
        wlcp_rg_message(g, 0x5203, bad, 6, t); /* not a route guidance update */
    }
    memset(big, 0, sizeof big);
    big[0] = 0;
    big[1] = 6;
    big[5] = 3;
    big[6] = (uint8_t)((sizeof big - 6) >> 8);
    big[7] = (uint8_t)(sizeof big - 6);
    big[9] = 3;
    wlcp_rg_message(g, 0x5202, big, sizeof big, t);
    CHECK(g->seq == 0 && g->n_foreign == 2 && g->n_bad == 1 && g->n_big == 1);
    {
        msg m;
        m_begin(&m, 0x5204, 0xFFFF);
        iap2_wr_param_u16(&m.w, 1, 1);
        m_send(g, &m, t);
    }
    CHECK(g->seq == 1);
    /* a list that already carries 16 next to ours stays as it is (no duplicate 16) */
    {
        msg m;
        m_begin(&m, 0x5201, 0xFFFF);
        {
            uint8_t l[4] = {0, 3, 0, 16};
            iap2_wr_param(&m.w, 0, l, 4);
        }
        iap2_wr_param_u8(&m.w, 1, 1);
        m_send(g, &m, t);
    }
    wlcp_rg_poll(g, t);
    CHECK(mb_load(g->path, &g_mb) == 0 && g_mb.seq == 2 && g_mb.id[0] == 0x5204 && mb_comp(&g_mb, 0) == -1 && mb_comp(&g_mb, 1) == 3);

    /* the ring: 40 events without a poll; every event was in a written file (16 and 32 written before the 17th and 33rd) */
    for (i = 0; i < 40; i++) {
        maneuver(g, 3, 10 + i, 1, 0, 0, 0, 0, t);
        if (i == 16 || i == 32) {
            CHECK(mb_load(g->path, &g_mb) == 0 && g_mb.seq == (uint32_t)(i + 2) && g_mb.count == 16);
        }
    }
    CHECK(wlcp_rg_poll(g, t) >= 0 && mb_load(g->path, &g_mb) == 0 && g_mb.seq == 42 && g_mb.count == 16 && g_mb.evseq[0] == 27);

    /* the directory goes away (ramdisk cleaned): made again at the next write */
    unlink(g->path);
    rename(P("wl-rg/adapter-status.txt"), P("adapter-status.saved"));
    CHECK(rmdir(P("wl-rg")) == 0);
    CHECK(wlcp_rg_poll(g, t + 500) >= 0 && mb_load(g->path, &g_mb) == 0 && g->n_werr == 0);
    rename(P("adapter-status.saved"), P("wl-rg/adapter-status.txt"));
    CHECK(!exists(P("wl-rg/latest.bin.tmp")));

    /* end: state 0 once, the linger, then only latest.bin removed */
    t += 1000;
    ser = g->serial;
    wlcp_rg_end(g, t);
    CHECK(mb_load(g->path, &g_mb) == 0 && g_mb.serial == ser + 1 && g_mb.seq == 43);
    CHECK(wlcp_rg_poll(g, t + 999) == 1 && exists(g->path) && mb_load(g->path, &g_mb) == 0 && g_mb.serial == ser + 1); /* no heartbeat */
    CHECK(wlcp_rg_poll(g, t + 1000) == -1 && !exists(g->path) && !exists(P("wl-rg/latest.bin.tmp")));
    CHECK(exists(P("wl-rg")) && file_has(P("wl-rg/adapter-status.txt"), "consumer"));
    CHECK(wlcp_rg_poll(g, t + 5000) == -1 && !exists(g->path));
    wlcp_rg_end(g, t + 5000); /* a second end: nothing */
    CHECK(!exists(g->path));

    /* a new session: new nonce, serial goes on, sequence from 0 */
    t += 3000;
    CHECK(wlcp_rg_begin(g, t) == 0 && mb_load(g->path, &g_mb) == 0 && g_mb.nonce != nonce && g_mb.serial > ser + 1 && g_mb.seq == 0);
    /* a new session within the linger keeps the file (no removal of the new baseline) */
    wlcp_rg_end(g, t);
    CHECK(wlcp_rg_begin(g, t + 10) == 0);
    CHECK(wlcp_rg_poll(g, t + 2000) >= 0 && mb_load(g->path, &g_mb) == 0 && g_mb.seq == 0);
    /* daemon exit: state 0 and latest.bin gone at once */
    wlcp_rg_shutdown(g, t + 2000);
    CHECK(!exists(g->path) && file_has(P("wl-rg/adapter-status.txt"), "consumer"));

    /* write failure (directory two levels deep, not made): counted and logged with errno only */
    conf(&c);
    snprintf(c.rg_mailbox_path, sizeof c.rg_mailbox_path, "%s", P("no/such/latest.bin"));
    wlcp_rg_init(g, &c);
    CHECK(wlcp_rg_begin(g, t) == -1 && g->n_werr == 1);
    route(g, 3, 1, 1, 10, -1, -1, NULL, -1, t);
    {   /* still dirty, but the next try waits one heartbeat (review 2026-11-28: no busy loop) */
        int r = wlcp_rg_poll(g, t);
        CHECK(r > 0 && g->n_werr == 1);
        CHECK(wlcp_rg_poll(g, t + 500) > 0 && g->n_werr == 2);
    }
    wlcp_rg_end(g, t);
    wlcp_rg_poll(g, t + 1000);
    lg = slurp(P("rg.log"));
    CHECK(lg && strstr(lg, "route guidance mailbox: write failed (errno 2"));
    CHECK(lg && strstr(lg, "route guidance mailbox: started (component 3 shown as 16)"));
    CHECK(lg && strstr(lg, "route guidance: route state 1") && strstr(lg, "latest.bin removed"));
    CHECK(lg && strstr(lg, "route guidance 0x5201 for another component (or none): left out"));
    CHECK(lg && !strstr(lg, "Main Street") && !strstr(lg, "Apple Maps") && !strstr(lg, "Turn here"));
    free(lg);
}

static void test_sample(void)
{
    wlcp_conf c;
    wlcp_rg *g = &g_rg;
    uint32_t t = 90000;
    char *s;
    printf("diagnostic sample switch\n");
    unlink(P("rg-sample.txt"));
    conf(&c);
    /* off: no flag file */
    wlcp_rg_init(g, &c);
    CHECK(wlcp_rg_begin(g, t) == 0);
    route(g, 3, 1, 1, 250, 12000, 900, "Main Street", -1, t);
    wlcp_rg_end(g, t);
    wlcp_rg_poll(g, t + 1000);
    CHECK(!exists(P("rg-sample.txt")));
    /* on: the flag file at the start of the mailbox session */
    put(P("RG_SAMPLE_ON"), "");
    CHECK(wlcp_rg_begin(g, t) == 0 && g->sample_on);
    unlink(P("RG_SAMPLE_ON")); /* checked at the start only */
    route(g, 3, 1, 1, 250, 12000, 900, "Main \"Street\"", -1, t + 5);
    maneuver(g, 3, 1, 30, 0, 1, -45, 1, t + 6);
    lanes(g, 3, 1, t + 7);
    route(g, 5, 1, 1, 250, -1, -1, NULL, -1, t + 8); /* another component: sampled as sent, not in the mailbox */
    s = slurp(P("rg-sample.txt"));
    CHECK(s && strstr(s, "# session "));
    CHECK(s && strstr(s, "t=5 5201 len=") && strstr(s, "0=[3] 1=1 3=\"Main \\x22Street\\x22\" 6=900 7=12000 10=250 13=[1]"));
    CHECK(s && strstr(s, "19=\"Apple Maps\" | hex 0006000000030005000101"));
    CHECK(s && strstr(s, "t=6 5202 len=") && strstr(s, "1=1 2=\"Turn here\" 3=30 8=0 9=1 11=-45"));
    CHECK(s && strstr(s, "t=7 5204 len=") && strstr(s, "1=1 2={0=0 1=0 2=-90} 2={0=1 1=2 2=0 3=0}"));
    CHECK(s && strstr(s, "t=8 5201 len=") && strstr(s, "0=[5]"));
    free(s);
    wlcp_rg_end(g, t + 10);
    wlcp_rg_poll(g, t + 2000);
    /* the cap: the file stops growing, one log line */
    conf(&c);
    c.rg_sample_cap_kb = 1;
    put(P("RG_SAMPLE_ON"), "");
    unlink(P("rg-sample.txt"));
    wlcp_rg_init(g, &c);
    CHECK(wlcp_rg_begin(g, t) == 0);
    {
        int i;
        for (i = 0; i < 40; i++)
            route(g, 3, 1, 1, 250 + i, 12000, 900, "Main Street", -1, t);
    }
    CHECK(fsize(P("rg-sample.txt")) > 512 && fsize(P("rg-sample.txt")) <= 1024 && g->sample_full);
    CHECK(file_has(P("rg.log"), "route guidance sample: size cap of 1 KB reached"));
    wlcp_rg_end(g, t);
    wlcp_rg_poll(g, t + 1000);
    unlink(P("RG_SAMPLE_ON"));
    /* the flag path empty = off even with the file present */
    conf(&c);
    c.rg_sample_flag[0] = 0;
    put(P("RG_SAMPLE_ON"), "");
    wlcp_rg_init(g, &c);
    CHECK(wlcp_rg_begin(g, t) == 0 && !g->sample_on);
    wlcp_rg_shutdown(g, t);
    CHECK(!file_has(P("rg.log"), "Main Street"));
}

static void test_conf_keys(void)
{
    wlcp_conf c;
    char err[160];
    printf("configuration keys\n");
    wlcp_conf_defaults(&c);
    CHECK(!strcmp(c.rg_mailbox_path, "/ramdisk/pmcp-wl-rg/latest.bin") && c.rg_mailbox_comp == 16 &&
          !strcmp(c.rg_sample_flag, "/mnt/persist/wlcp/RG_SAMPLE_ON") && !strcmp(c.rg_sample_path, "/ramdisk/wlcp/rg-sample.txt") &&
          c.rg_sample_cap_kb == 256);
    CHECK(wlcp_conf_set(&c, "rg_mailbox_path", "", err, sizeof err) == 0 && !c.rg_mailbox_path[0]);
    CHECK(wlcp_conf_set(&c, "rg_mailbox_path", "relative/latest.bin", err, sizeof err) == -1);
    CHECK(wlcp_conf_set(&c, "rg_mailbox_path", "/ramdisk/x/latest.bin", err, sizeof err) == 0);
    CHECK(wlcp_conf_set(&c, "rg_mailbox_component", "0", err, sizeof err) == 0 && c.rg_mailbox_comp == 0);
    CHECK(wlcp_conf_set(&c, "rg_mailbox_component", "65536", err, sizeof err) == -1);
    CHECK(wlcp_conf_set(&c, "rg_sample_flag", "", err, sizeof err) == 0 && !c.rg_sample_flag[0]);
    CHECK(wlcp_conf_set(&c, "rg_sample_path", "", err, sizeof err) == -1);
    CHECK(wlcp_conf_set(&c, "rg_sample_cap_kb", "0", err, sizeof err) == -1 && wlcp_conf_set(&c, "rg_sample_cap_kb", "64", err, sizeof err) == 0);
}

/* rg_mailbox_component = 0: the phone's component id stays */
static void test_keep_component(void)
{
    wlcp_conf c;
    wlcp_rg *g = &g_rg;
    printf("component shown as sent\n");
    conf(&c);
    c.rg_mailbox_comp = 0;
    wlcp_rg_init(g, &c);
    CHECK(wlcp_rg_begin(g, 1) == 0);
    route(g, 3, 1, -1, -1, -1, -1, NULL, -1, 2);
    wlcp_rg_poll(g, 2);
    CHECK(mb_load(g->path, &g_mb) == 0 && g_mb.seq == 1 && mb_comp(&g_mb, 0) == 3);
    wlcp_rg_shutdown(g, 3);
    CHECK(!exists(g->path));
}

/* review 2026-11-28: a mailbox that cannot be written (ramdisk full, directory read-only) must not make the poll return 0 again and
   again (busy loop of the daemon); the next try waits one heartbeat, and it recovers when writing works again */
static void test_write_fail(void)
{
    wlcp_conf c;
    wlcp_rg *g = &g_rg;
    uint32_t t = 900000;
    int r;
    printf("write failure: no busy loop\n");
    conf(&c);
    snprintf(c.rg_mailbox_path, sizeof c.rg_mailbox_path, "%s", P("ro/latest.bin"));
    mkdir(P("ro"), 0755);
    wlcp_rg_init(g, &c);
    CHECK(wlcp_rg_begin(g, t) == 0);
    chmod(P("ro"), 0555);
    route(g, 3, 1, 1, 250, 12000, 900, "Main", -1, t);
    r = wlcp_rg_poll(g, t);
    CHECK(r > 0 && r <= 500);
    CHECK(wlcp_rg_poll(g, t + 1) > 0);
    CHECK(g->n_werr >= 1);
    chmod(P("ro"), 0755);
    CHECK(wlcp_rg_poll(g, t + 600) >= 0 && !g->wfail && mb_load(g->path, &g_mb) == 0);
    wlcp_rg_end(g, t + 700);
    wlcp_rg_poll(g, t + 5000);
    CHECK(!exists(P("ro/latest.bin")));
}

int main(int argc, char **argv)
{
    char cmd[300];
    setvbuf(stdout, NULL, _IONBF, 0);
    snprintf(g_dir, sizeof g_dir, "/tmp/wlcpd-rg.XXXXXX");
    if (!mkdtemp(g_dir)) {
        printf("mkdtemp failed\n");
        return 1;
    }
    if (argc > 1)
        snprintf(g_steps, sizeof g_steps, "%s", argv[1]);
    wlcp_log_open(P("rg.log"), 128 * 1024, WL_DEBUG, 0);
    test_conf_keys();
    test_scenario();
    test_mailbox();
    test_sample();
    test_keep_component();
    test_write_fail();
    wlcp_log_close();
    if (getenv("WLCP_RG_KEEP"))
        printf("kept %s\n", g_dir);
    else {
        snprintf(cmd, sizeof cmd, "rm -rf %s", g_dir);
        if (system(cmd)) {
        }
    }
    printf("\n%d checks, %d failed%s\n", g_checks, g_fail, g_steps[0] ? "" : "");
    if (g_steps[0])
        printf("steps: %d files in %s\n", g_step, g_steps);
    printf(g_fail ? "FAILED\n" : "ALL TESTS PASSED\n");
    return g_fail ? 1 : 0;
}
