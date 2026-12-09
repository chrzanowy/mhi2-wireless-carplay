/* SPDX-License-Identifier: GPL-3.0-or-later
 * Host tests for the wlcpd transport-independent pieces: link layer, message framing, authentication, identification and the
 * Wi-Fi configuration reply, against a simulated phone (a second link instance) over lossy in-memory pipes with a fake clock.
 * All identifiers below are made up. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../iap2_auth.h"
#include "../iap2_carplay.h"
#include "../iap2_ident.h"
#include "../iap2_link.h"
#include "../iap2_msg.h"

static int g_fail, g_checks;
#define CHECK(c) \
    do { \
        g_checks++; \
        if (!(c)) { \
            g_fail++; \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
        } \
    } while (0)

/* ---------- simulation ---------- */

#define NPK 64
#define PKMAX 8192
typedef struct {
    uint8_t d[NPK][PKMAX];
    size_t n[NPK];
    int cnt;
    int drop_n;        /* drop the next n packets */
    int corrupt_pl;    /* flip a payload bit in the next n packets with payload */
    int corrupt_hdr;   /* flip a header bit in the next n packets */
    int dup_n;         /* deliver the next n packets twice */
} pipe_t;

typedef struct {
    iap2_link l;
    iap2_auth auth;
    int use_auth;
    pipe_t *out;
    uint8_t in[16][PKMAX];
    size_t inlen[16];
    int nin;
    int states[16], nstates;
    int last_why;
} node;

static uint32_t g_now;

static void node_tx(void *c, const uint8_t *p, size_t n)
{
    node *x = c;
    if (x->out->cnt < NPK && n <= PKMAX) {
        memcpy(x->out->d[x->out->cnt], p, n);
        x->out->n[x->out->cnt++] = n;
    }
}

static void node_state(void *c, iap2_link_state st, int why)
{
    node *x = c;
    if (x->nstates < 16)
        x->states[x->nstates++] = (int)st;
    x->last_why = why;
}

static int ident_hook(node *x, const iap2_msg_view *m);
static void node_data(void *c, uint8_t sess, const uint8_t *p, size_t n)
{
    node *x = c;
    iap2_msg_view m;
    (void)sess;
    if (x->nin < 16 && n <= PKMAX) {
        memcpy(x->in[x->nin], p, n);
        x->inlen[x->nin++] = n;
    }
    if (x->use_auth && !iap2_msg_parse(p, n, &m)) {
        uint8_t out[PKMAX];
        size_t ol;
        iap2_auth_result r = iap2_auth_handle(&x->auth, &m, out, sizeof out, &ol);
        if (r == IAP2_AUTH_REPLY)
            iap2_link_send_control(&x->l, out, ol, g_now);
        else if (r == IAP2_AUTH_NOT_MINE)
            ident_hook(x, &m);
    }
}

static void node_init(node *x, pipe_t *out, const iap2_link_params *p, uint8_t seq)
{
    iap2_link_cb cb;
    memset(x, 0, sizeof *x);
    x->out = out;
    cb.ctx = x;
    cb.tx = node_tx;
    cb.on_data = node_data;
    cb.on_state = node_state;
    CHECK(iap2_link_init(&x->l, p, &cb, seq) == 0);
}

static void deliver(pipe_t *p, node *to)
{
    int i, cnt = p->cnt;
    static uint8_t tmp[NPK][PKMAX];
    static size_t tn[NPK];
    memcpy(tmp, p->d, sizeof(uint8_t) * (size_t)cnt * PKMAX);
    memcpy(tn, p->n, sizeof(size_t) * (size_t)cnt);
    p->cnt = 0;
    for (i = 0; i < cnt; i++) {
        if (p->drop_n > 0) {
            p->drop_n--;
            continue;
        }
        if (p->corrupt_hdr > 0) {
            p->corrupt_hdr--;
            tmp[i][5] ^= 0x01;
        } else if (p->corrupt_pl > 0 && tn[i] > IAP2_HDR_LEN + 2) {
            p->corrupt_pl--;
            tmp[i][IAP2_HDR_LEN + 1] ^= 0x10;
        }
        iap2_link_input(&to->l, tmp[i], tn[i], g_now);
        if (p->dup_n > 0) {
            p->dup_n--;
            iap2_link_input(&to->l, tmp[i], tn[i], g_now);
        }
    }
}

static void pump(node *a, node *b, pipe_t *ab, pipe_t *ba)
{
    int k;
    for (k = 0; k < 20 && (ab->cnt || ba->cnt); k++) {
        deliver(ab, b);
        deliver(ba, a);
    }
}

static void advance(node *a, node *b, pipe_t *ab, pipe_t *ba, uint32_t ms)
{
    uint32_t end = g_now + ms;
    while ((int32_t)(end - g_now) > 0) {
        uint32_t step = end - g_now > 10 ? 10 : end - g_now;
        g_now += step;
        iap2_link_poll(&a->l, g_now);
        iap2_link_poll(&b->l, g_now);
        pump(a, b, ab, ba);
    }
}

static void phone_params(iap2_link_params *p)
{
    iap2_link_default_params(p);
    p->max_outstanding = 0x7F;
    p->max_pkt_len = 0xFFFF;
    p->n_sessions = 3;
    p->sess[0] = (iap2_session_def){1, 0, 2};
    p->sess[1] = (iap2_session_def){2, 1, 1};
    p->sess[2] = (iap2_session_def){3, 2, 1};
}

static void driver_params(iap2_link_params *p) /* the unit's USB driver values, from the real log */
{
    memset(p, 0, sizeof *p);
    p->version = 1;
    p->max_outstanding = 1;
    p->max_pkt_len = 0x1000;
    p->retrans_ms = 2000;
    p->cumack_ms = 22;
    p->max_retrans = 30;
    p->max_cumack = 1;
    p->n_sessions = 3;
    p->sess[0] = (iap2_session_def){1, 0, 2};
    p->sess[1] = (iap2_session_def){2, 1, 1};
    p->sess[2] = (iap2_session_def){3, 2, 1};
}

/* ---------- fake signer (not a real signature: a reversible byte mix both sides can compute) ---------- */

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
static int fk_sign(void *c, const uint8_t *ch, size_t n, uint8_t *sig, size_t cap, size_t *len)
{
    (void)c;
    if (cap < 128 || n == 0)
        return -1;
    fk_sig_ref(ch, n, sig);
    *len = 128;
    return 0;
}
static const iap2_signer g_fake = {NULL, fk_cert, fk_sign};

/* ---------- accessory application hook for identification / Wi-Fi ---------- */

static iap2_ident g_ident;
static iap2_wifi_cfg g_wifi;

static void fill_ident(iap2_ident *d)
{
    memset(d, 0, sizeof *d);
    strcpy(d->name, "TESTCAR");
    strcpy(d->model, "MODEL-X");
    strcpy(d->manufacturer, "TESTMAKER");
    strcpy(d->serial, "SN-0000");
    strcpy(d->firmware, "1.0.0");
    strcpy(d->hardware, "1.0.0");
    d->sent[0] = 0x5703;
    d->sent[1] = 0xFFFB;
    d->n_sent = 2;
    d->recv[0] = 0x5702;
    d->recv[1] = 0x1D00;
    d->recv[2] = 0xFFFA;
    d->n_recv = 3;
    d->has_power = 1;
    d->power_source = 2;
    d->has_current = 1;
    d->max_current = 0;
    strcpy(d->cur_lang, "en");
    strcpy(d->sup_lang[0], "en");
    strcpy(d->sup_lang[1], "fr");
    d->n_sup_lang = 2;
    d->bt.present = 1;
    d->bt.id = 0x1111;
    strcpy(d->bt.name, "bluetooth");
    d->bt.iap2 = 1;
    d->bt.has_mac = 1;
    memcpy(d->bt.mac, "\x02\x11\x22\x33\x44\x55", 6);
    d->wifi.present = 1;
    d->wifi.id = 0x2222;
    strcpy(d->wifi.name, "wifi");
    d->wifi.iap2 = 0;
    d->wifi.carplay = 1;
}

static int ident_hook(node *x, const iap2_msg_view *m)
{
    uint8_t out[PKMAX];
    int n;
    if (m->id == IAP2_ID_START_IDENTIFICATION) {
        n = iap2_ident_build(&g_ident, out, sizeof out);
        if (n > 0)
            iap2_link_send_control(&x->l, out, (size_t)n, g_now);
        return 1;
    }
    if (iap2_wifi_is_request(m)) {
        n = iap2_wifi_build_reply(&g_wifi, out, sizeof out);
        if (n > 0)
            iap2_link_send_control(&x->l, out, (size_t)n, g_now);
        return 1;
    }
    return 0;
}

/* ---------- helpers ---------- */

static int send_msg(node *x, uint16_t id)
{
    uint8_t b[16];
    iap2_wr w;
    iap2_wr_init(&w, b, sizeof b);
    iap2_wr_msg_begin(&w, id);
    return iap2_link_send_control(&x->l, b, (size_t)iap2_wr_msg_end(&w), g_now);
}

static int last_id(node *x)
{
    iap2_msg_view m;
    if (!x->nin || iap2_msg_parse(x->in[x->nin - 1], x->inlen[x->nin - 1], &m))
        return -1;
    return m.id;
}

typedef struct {
    node acc, ph;
    pipe_t a2p, p2a;
} rig;

static rig *rig_new(const iap2_link_params *ap, const iap2_link_params *pp, int phone_initiates)
{
    rig *r = calloc(1, sizeof *r);
    g_now = 1000;
    node_init(&r->acc, &r->a2p, ap, 0x0F);
    node_init(&r->ph, &r->p2a, pp, 0x31);
    r->acc.use_auth = 1;
    iap2_auth_init(&r->acc.auth, &g_fake, 20);
    if (phone_initiates)
        iap2_link_start(&r->ph.l, g_now);
    else
        iap2_link_start(&r->acc.l, g_now);
    pump(&r->acc, &r->ph, &r->a2p, &r->p2a);
    return r;
}
static void rig_free(rig *r)
{
    iap2_link_free(&r->acc.l);
    iap2_link_free(&r->ph.l);
    free(r);
}

/* ---------- tests ---------- */

static const uint8_t G_SYN[] = {0xFF, 0x5A, 0x00, 0x1D, 0x80, 0x0F, 0x00, 0x00, 0xFB, 0x01, 0x01, 0x10, 0x00, 0x07, 0xD0,
                                0x00, 0x16, 0x1E, 0x01, 0x01, 0x00, 0x02, 0x02, 0x01, 0x01, 0x03, 0x02, 0x01, 0xD5};
static const uint8_t G_SYNACK[] = {0xFF, 0x5A, 0x00, 0x1D, 0xC0, 0x32, 0x0F, 0x00, 0x89, 0x01, 0x7F, 0xFF, 0xFF, 0x07, 0xD0,
                                   0x00, 0x16, 0x1E, 0x01, 0x01, 0x00, 0x02, 0x02, 0x01, 0x01, 0x03, 0x02, 0x01, 0x69};
static const uint8_t G_ACK[] = {0xFF, 0x5A, 0x00, 0x09, 0x40, 0x0F, 0x32, 0x00, 0x1D};

static void test_golden(void)
{
    pipe_t *o = calloc(1, sizeof *o);
    node a;
    iap2_link_params p;
    iap2_link_state st;
    uint8_t startid[16], pk[32];
    iap2_wr w;
    int n;
    printf("golden packets from the unit's USB driver log\n");
    g_now = 5;
    driver_params(&p);
    node_init(&a, o, &p, 0x0F);
    iap2_link_start(&a.l, g_now);
    CHECK(o->cnt == 1 && o->n[0] == sizeof G_SYN && !memcmp(o->d[0], G_SYN, sizeof G_SYN)); /* SYN is byte identical */
    o->cnt = 0;
    iap2_link_input(&a.l, G_SYNACK, sizeof G_SYNACK, g_now);
    st = iap2_link_get_state(&a.l);
    CHECK(st == IAP2_LINK_UP);
    CHECK(o->cnt == 1 && o->n[0] == sizeof G_ACK && !memcmp(o->d[0], G_ACK, sizeof G_ACK)); /* ACK is byte identical */
    CHECK(a.l.control_id == 1 && a.l.neg.max_pkt_len == 0xFFFF && a.l.neg.max_outstanding == 0x7F);
    o->cnt = 0;
    /* phone's StartIdentification: seq 0x33, ack 0x0F, session 1 */
    iap2_wr_init(&w, startid, sizeof startid);
    iap2_wr_msg_begin(&w, IAP2_ID_START_IDENTIFICATION);
    n = iap2_wr_msg_end(&w);
    CHECK(n == 6);
    n = iap2_build_packet(pk, sizeof pk, IAP2_CTRL_ACK, 0x33, 0x0F, 1, startid, 6);
    CHECK(n == 16 && !memcmp(pk, "\xFF\x5A\x00\x10\x40\x33\x0F\x01\x14", 9)); /* header checksum matches the log */
    iap2_link_input(&a.l, pk, (size_t)n, g_now);
    CHECK(a.nin == 1);
    CHECK(o->cnt == 1 && o->n[0] == 9 && !memcmp(o->d[0], "\xFF\x5A\x00\x09\x40\x0F\x33\x00", 8)); /* ack 0x33 */
    o->cnt = 0;
    send_msg(&a, IAP2_ID_IDENTIFICATION_INFORMATION);
    CHECK(o->cnt == 1 && o->d[0][5] == 0x10 && o->d[0][6] == 0x33 && o->d[0][7] == 1); /* seq 0x10 ack 0x33 session 1 */
    iap2_link_free(&a.l);
    free(o);
}

static void test_sync(int phone_initiates)
{
    iap2_link_params ap, pp;
    rig *r;
    printf("link sync, %s initiates\n", phone_initiates ? "phone" : "accessory");
    iap2_link_default_params(&ap);
    phone_params(&pp);
    r = rig_new(&ap, &pp, phone_initiates);
    CHECK(iap2_link_get_state(&r->acc.l) == IAP2_LINK_UP);
    CHECK(iap2_link_get_state(&r->ph.l) == IAP2_LINK_UP);
    CHECK(r->acc.last_why == IAP2_WHY_SYNC_OK);
    CHECK(r->acc.l.have_control && r->acc.l.control_id == 1);
    CHECK(r->ph.l.have_control && r->ph.l.control_id == 1);
    /* data both ways */
    CHECK(send_msg(&r->ph, IAP2_ID_START_IDENTIFICATION) == 0);
    pump(&r->acc, &r->ph, &r->a2p, &r->p2a);
    CHECK(r->acc.nin == 1 && last_id(&r->acc) == IAP2_ID_START_IDENTIFICATION);
    CHECK(send_msg(&r->acc, IAP2_ID_IDENTIFICATION_ACCEPTED) == 0);
    pump(&r->acc, &r->ph, &r->a2p, &r->p2a);
    CHECK(r->ph.nin == 1 && last_id(&r->ph) == IAP2_ID_IDENTIFICATION_ACCEPTED);
    advance(&r->acc, &r->ph, &r->a2p, &r->p2a, 100);
    CHECK(r->acc.l.win_count == 0 && r->ph.l.win_count == 0); /* everything acknowledged */
    CHECK(r->acc.l.st_retrans == 0 && r->ph.l.st_retrans == 0);
    rig_free(r);
}

static void test_detect(void)
{
    iap2_link_params ap;
    node a;
    pipe_t *o = calloc(1, sizeof *o);
    printf("detect sequence\n");
    iap2_link_default_params(&ap);
    node_init(&a, o, &ap, 1);
    iap2_link_input(&a.l, iap2_detect_seq, 6, 0);
    CHECK(a.l.st_detect == 1 && o->cnt == 1 && o->n[0] == 6 && !memcmp(o->d[0], iap2_detect_seq, 6));
    iap2_link_free(&a.l);
    free(o);
}

static void test_retransmit(void)
{
    iap2_link_params ap, pp;
    rig *r;
    printf("retransmission on a lost packet\n");
    iap2_link_default_params(&ap);
    phone_params(&pp);
    r = rig_new(&ap, &pp, 0);
    r->a2p.drop_n = 1;
    CHECK(send_msg(&r->acc, IAP2_ID_IDENTIFICATION_ACCEPTED) == 0);
    pump(&r->acc, &r->ph, &r->a2p, &r->p2a);
    CHECK(r->ph.nin == 0 && r->acc.l.win_count == 1);
    advance(&r->acc, &r->ph, &r->a2p, &r->p2a, 1500);
    CHECK(r->ph.nin == 0 && r->acc.l.st_retrans == 0); /* not yet: timeout is 2000 ms */
    advance(&r->acc, &r->ph, &r->a2p, &r->p2a, 600);
    CHECK(r->ph.nin == 1 && last_id(&r->ph) == IAP2_ID_IDENTIFICATION_ACCEPTED);
    CHECK(r->acc.l.st_retrans == 1 && r->acc.l.win_count == 0);
    /* lost ACK: the data arrived, the ack did not; the duplicate must not be delivered twice */
    r->p2a.drop_n = 1;
    send_msg(&r->acc, IAP2_ID_IDENTIFICATION_REJECTED);
    pump(&r->acc, &r->ph, &r->a2p, &r->p2a);
    CHECK(r->ph.nin == 2 && r->acc.l.win_count == 1);
    advance(&r->acc, &r->ph, &r->a2p, &r->p2a, 2100);
    CHECK(r->ph.nin == 2 && r->ph.l.st_dup == 1 && r->acc.l.win_count == 0);
    /* link with an unanswered peer: retries run out */
    r->a2p.drop_n = 1000;
    send_msg(&r->acc, IAP2_ID_IDENTIFICATION_ACCEPTED);
    advance(&r->acc, &r->ph, &r->a2p, &r->p2a, 2000u * 31 + 100);
    CHECK(iap2_link_get_state(&r->acc.l) == IAP2_LINK_DEAD && r->acc.last_why == IAP2_WHY_RETRANS_EXHAUSTED);
    CHECK(r->acc.l.st_retrans == 2 + 30 - 1 || r->acc.l.st_retrans >= 30);
    rig_free(r);
}

static void test_syn_retry(void)
{
    iap2_link_params ap;
    node a;
    pipe_t *o = calloc(1, sizeof *o);
    printf("SYN without answer\n");
    iap2_link_default_params(&ap);
    ap.retrans_ms = 100;
    ap.max_retrans = 3;
    node_init(&a, o, &ap, 7);
    g_now = 0;
    iap2_link_start(&a.l, 0);
    CHECK(o->cnt == 1);
    for (g_now = 10; g_now < 1000; g_now += 10)
        iap2_link_poll(&a.l, g_now);
    CHECK(o->cnt == 3 && iap2_link_get_state(&a.l) == IAP2_LINK_DEAD && a.last_why == IAP2_WHY_SYN_TIMEOUT);
    iap2_link_free(&a.l);
    free(o);
}

static void test_checksum(void)
{
    iap2_link_params ap, pp;
    rig *r;
    uint8_t junk[] = {0x00, 0xFF, 0x13, 0xFF, 0x5A, 0x00}; /* garbage that contains a false start */
    uint8_t pk[64], pl[8];
    iap2_wr w;
    int n, i;
    printf("checksum errors and resynchronisation\n");
    iap2_link_default_params(&ap);
    phone_params(&pp);
    r = rig_new(&ap, &pp, 0);
    /* corrupt payload */
    r->a2p.corrupt_pl = 1;
    send_msg(&r->acc, IAP2_ID_IDENTIFICATION_ACCEPTED);
    pump(&r->acc, &r->ph, &r->a2p, &r->p2a);
    CHECK(r->ph.nin == 0 && r->ph.l.st_bad_payload == 1);
    advance(&r->acc, &r->ph, &r->a2p, &r->p2a, 2100); /* retransmission delivers the intact copy */
    CHECK(r->ph.nin == 1 && last_id(&r->ph) == IAP2_ID_IDENTIFICATION_ACCEPTED);
    /* corrupt header */
    r->a2p.corrupt_hdr = 1;
    send_msg(&r->acc, IAP2_ID_IDENTIFICATION_REJECTED);
    pump(&r->acc, &r->ph, &r->a2p, &r->p2a);
    CHECK(r->ph.nin == 1 && r->ph.l.st_bad_hdr >= 1);
    advance(&r->acc, &r->ph, &r->a2p, &r->p2a, 2100);
    CHECK(r->ph.nin == 2 && last_id(&r->ph) == IAP2_ID_IDENTIFICATION_REJECTED);
    /* junk before a good packet, fed one byte at a time; the phone (as sender) next seq */
    iap2_wr_init(&w, pl, sizeof pl);
    iap2_wr_msg_begin(&w, IAP2_ID_START_IDENTIFICATION);
    iap2_wr_msg_end(&w);
    n = iap2_build_packet(pk, sizeof pk, IAP2_CTRL_ACK, (uint8_t)(r->ph.l.send_seq + 1), r->ph.l.recv_seq, 1, pl, 6);
    for (i = 0; i < (int)sizeof junk; i++)
        iap2_link_input(&r->acc.l, junk + i, 1, g_now);
    for (i = 0; i < n; i++)
        iap2_link_input(&r->acc.l, pk + i, 1, g_now);
    CHECK(r->acc.nin == 1 && last_id(&r->acc) == IAP2_ID_START_IDENTIFICATION);
    /* a duplicate delivery is dropped */
    r->p2a.cnt = 0;
    r->a2p.cnt = 0;
    iap2_link_input(&r->acc.l, pk, (size_t)n, g_now);
    CHECK(r->acc.nin == 1 && r->acc.l.st_dup == 1);
    /* a too long packet length is a bad header, not a hang */
    {
        uint8_t big[IAP2_HDR_LEN] = {0xFF, 0x5A, 0xFF, 0xFF, 0x40, 0, 0, 1, 0};
        big[8] = iap2_cksum(big, 8);
        iap2_link_input(&r->acc.l, big, sizeof big, g_now);
        CHECK(r->acc.l.st_bad_hdr >= 1);
    }
    rig_free(r);
}

static void test_msg(void)
{
    uint8_t b[256];
    iap2_wr w;
    iap2_msg_view m;
    iap2_param p;
    const uint8_t *cur, *end;
    char s[16];
    uint16_t u16;
    uint32_t u32;
    uint8_t u8;
    int n;
    printf("message framing, nested groups\n");
    iap2_wr_init(&w, b, sizeof b);
    iap2_wr_msg_begin(&w, 0x1234);
    iap2_wr_param_str(&w, 0, "abc");
    iap2_wr_group_begin(&w, 5);
    iap2_wr_param_u16(&w, 0, 0xBEEF);
    iap2_wr_group_begin(&w, 7);
    iap2_wr_param_u32(&w, 1, 0x01020304);
    iap2_wr_param_none(&w, 2);
    iap2_wr_group_end(&w);
    iap2_wr_group_end(&w);
    iap2_wr_param_u8(&w, 9, 0x7E);
    n = iap2_wr_msg_end(&w);
    CHECK(n > 0 && b[0] == 0x40 && b[1] == 0x40 && ((b[2] << 8) | b[3]) == n && b[4] == 0x12 && b[5] == 0x34);
    CHECK(iap2_msg_parse(b, (size_t)n, &m) == 0 && m.id == 0x1234);
    CHECK(iap2_param_find(m.params, m.params_len, 0, &p) == 1 && iap2_param_str(&p, s, sizeof s) == 0 && !strcmp(s, "abc"));
    CHECK(p.len == 4); /* string carries its NUL, as in the unit's log */
    CHECK(iap2_param_find(m.params, m.params_len, 5, &p) == 1);
    cur = p.data;
    end = p.data + p.len;
    CHECK(iap2_param_next(&cur, end, &p) == 1 && p.id == 0 && iap2_param_u16(&p, &u16) == 0 && u16 == 0xBEEF);
    CHECK(iap2_param_next(&cur, end, &p) == 1 && p.id == 7);
    {
        const uint8_t *c2 = p.data, *e2 = p.data + p.len;
        CHECK(iap2_param_next(&c2, e2, &p) == 1 && iap2_param_u32(&p, &u32) == 0 && u32 == 0x01020304);
        CHECK(iap2_param_next(&c2, e2, &p) == 1 && p.id == 2 && p.len == 0);
        CHECK(iap2_param_next(&c2, e2, &p) == 0);
    }
    CHECK(iap2_param_next(&cur, end, &p) == 0);
    CHECK(iap2_param_find(m.params, m.params_len, 9, &p) == 1 && iap2_param_u8(&p, &u8) == 0 && u8 == 0x7E);
    CHECK(iap2_param_find(m.params, m.params_len, 99, &p) == 0);
    /* malformed input */
    CHECK(iap2_msg_parse(b, (size_t)n - 1, &m) == -1);          /* length mismatch */
    b[0] = 0x41;
    CHECK(iap2_msg_parse(b, (size_t)n, &m) == -1);              /* bad start */
    b[0] = 0x40;
    b[IAP2_MSG_HDR] = 0xFF;                                     /* first parameter claims 0xFFxx bytes */
    iap2_msg_parse(b, (size_t)n, &m);
    CHECK(iap2_param_find(m.params, m.params_len, 9, &p) == -1);
    /* writer errors */
    iap2_wr_init(&w, b, 10);
    iap2_wr_msg_begin(&w, 1);
    iap2_wr_param_u32(&w, 0, 1);
    CHECK(iap2_wr_msg_end(&w) == -1);                           /* overflow */
    iap2_wr_init(&w, b, sizeof b);
    iap2_wr_msg_begin(&w, 1);
    iap2_wr_group_begin(&w, 1);
    CHECK(iap2_wr_msg_end(&w) == -1);                           /* open group */
}

static void test_auth(void)
{
    iap2_link_params ap, pp;
    rig *r;
    uint8_t out[PKMAX], ch[20], sig[128], cert[FAKE_CERT_LEN];
    iap2_wr w;
    iap2_msg_view m;
    iap2_param p;
    size_t clen, i;
    printf("authentication exchange with the fake signer\n");
    iap2_link_default_params(&ap);
    phone_params(&pp);
    r = rig_new(&ap, &pp, 1);
    /* certificate */
    CHECK(send_msg(&r->ph, IAP2_ID_REQUEST_AUTH_CERTIFICATE) == 0);
    pump(&r->acc, &r->ph, &r->a2p, &r->p2a);
    CHECK(last_id(&r->ph) == IAP2_ID_AUTH_CERTIFICATE);
    CHECK(iap2_msg_parse(r->ph.in[r->ph.nin - 1], r->ph.inlen[r->ph.nin - 1], &m) == 0);
    CHECK(iap2_param_find(m.params, m.params_len, 0, &p) == 1 && p.len == FAKE_CERT_LEN);
    fk_cert(NULL, cert, sizeof cert, &clen);
    CHECK(p.len == clen && !memcmp(p.data, cert, clen));
    CHECK(r->acc.auth.state == IAP2_AUTH_CERT_SENT);
    /* challenge */
    for (i = 0; i < sizeof ch; i++)
        ch[i] = (uint8_t)(0xA0 + i);
    iap2_wr_init(&w, out, sizeof out);
    iap2_wr_msg_begin(&w, IAP2_ID_REQUEST_AUTH_CHALLENGE_RESPONSE);
    iap2_wr_param(&w, 0, ch, sizeof ch);
    CHECK(iap2_link_send_control(&r->ph.l, out, (size_t)iap2_wr_msg_end(&w), g_now) == 0);
    pump(&r->acc, &r->ph, &r->a2p, &r->p2a);
    CHECK(last_id(&r->ph) == IAP2_ID_AUTH_RESPONSE);
    iap2_msg_parse(r->ph.in[r->ph.nin - 1], r->ph.inlen[r->ph.nin - 1], &m);
    CHECK(iap2_param_find(m.params, m.params_len, 0, &p) == 1 && p.len == 128);
    fk_sig_ref(ch, sizeof ch, sig);
    CHECK(p.len == 128 && !memcmp(p.data, sig, 128));
    CHECK(r->acc.auth.state == IAP2_AUTH_RESPONSE_SENT);
    /* success */
    send_msg(&r->ph, IAP2_ID_AUTH_SUCCEEDED);
    pump(&r->acc, &r->ph, &r->a2p, &r->p2a);
    CHECK(r->acc.auth.state == IAP2_AUTH_SUCCEEDED);
    /* wrong challenge length: no reply, state failed */
    {
        iap2_auth a;
        size_t ol;
        uint8_t o2[64];
        iap2_msg_view mv;
        iap2_wr_init(&w, out, sizeof out);
        iap2_wr_msg_begin(&w, IAP2_ID_REQUEST_AUTH_CHALLENGE_RESPONSE);
        iap2_wr_param(&w, 0, ch, 19);
        iap2_msg_parse(out, (size_t)iap2_wr_msg_end(&w), &mv);
        iap2_auth_init(&a, &g_fake, 20);
        CHECK(iap2_auth_handle(&a, &mv, o2, sizeof o2, &ol) == IAP2_AUTH_ERROR && a.state == IAP2_AUTH_FAILED && ol == 0);
        /* failure message from the phone */
        iap2_wr_init(&w, out, sizeof out);
        iap2_wr_msg_begin(&w, IAP2_ID_AUTH_FAILED);
        iap2_msg_parse(out, (size_t)iap2_wr_msg_end(&w), &mv);
        CHECK(iap2_auth_handle(&a, &mv, o2, sizeof o2, &ol) == IAP2_AUTH_DONE_FAIL);
        /* unrelated message */
        iap2_wr_init(&w, out, sizeof out);
        iap2_wr_msg_begin(&w, 0x4E09);
        iap2_msg_parse(out, (size_t)iap2_wr_msg_end(&w), &mv);
        CHECK(iap2_auth_handle(&a, &mv, o2, sizeof o2, &ol) == IAP2_AUTH_NOT_MINE);
    }
    rig_free(r);
}

static void test_ident(void)
{
    uint8_t b[PKMAX];
    iap2_ident a, c;
    iap2_msg_view m;
    iap2_param p;
    int n;
    printf("identification round trip\n");
    fill_ident(&a);
    n = iap2_ident_build(&a, b, sizeof b);
    CHECK(n > 0);
    CHECK(iap2_msg_parse(b, (size_t)n, &m) == 0 && m.id == 0x1D01);
    CHECK(iap2_ident_parse(b, (size_t)n, &c) == 0);
    CHECK(!strcmp(c.name, a.name) && !strcmp(c.model, a.model) && !strcmp(c.manufacturer, a.manufacturer));
    CHECK(!strcmp(c.serial, a.serial) && !strcmp(c.firmware, a.firmware) && !strcmp(c.hardware, a.hardware));
    CHECK(c.n_sent == 2 && c.sent[0] == 0x5703 && c.sent[1] == 0xFFFB);
    CHECK(c.n_recv == 3 && c.recv[0] == 0x5702 && c.recv[1] == 0x1D00 && c.recv[2] == 0xFFFA);
    CHECK(c.has_power && c.power_source == 2 && c.has_current && c.max_current == 0);
    CHECK(!strcmp(c.cur_lang, "en") && c.n_sup_lang == 2 && !strcmp(c.sup_lang[1], "fr"));
    CHECK(c.bt.present && c.bt.id == 0x1111 && !strcmp(c.bt.name, "bluetooth") && c.bt.iap2 && c.bt.has_mac &&
          !memcmp(c.bt.mac, a.bt.mac, 6) && !c.bt.carplay);
    CHECK(c.wifi.present && c.wifi.id == 0x2222 && !strcmp(c.wifi.name, "wifi") && !c.wifi.iap2 && c.wifi.carplay);
    /* wire sizes as in the unit's USB log: Name "VOLKSWAGEN" -> param length 15, flag -> 4, u16 -> 6, u8 -> 5 */
    strcpy(a.name, "VOLKSWAGEN");
    n = iap2_ident_build(&a, b, sizeof b);
    iap2_msg_parse(b, (size_t)n, &m);
    CHECK(iap2_param_find(m.params, m.params_len, 0, &p) == 1 && p.len + 4 == 15);
    CHECK(iap2_param_find(m.params, m.params_len, 8, &p) == 1 && p.len + 4 == 5);
    CHECK(iap2_param_find(m.params, m.params_len, 9, &p) == 1 && p.len + 4 == 6);
    /* mandatory strings and overflow */
    a.serial[0] = 0;
    CHECK(iap2_ident_build(&a, b, sizeof b) == -1);
    fill_ident(&a);
    CHECK(iap2_ident_build(&a, b, 50) == -1);
    CHECK(iap2_ident_parse(b, 3, &c) == -1);
}

static void test_wifi(void)
{
    iap2_link_params ap, pp;
    rig *r;
    iap2_wifi_cfg got;
    uint8_t b[256];
    printf("Wi-Fi configuration reply\n");
    memset(&g_wifi, 0, sizeof g_wifi);
    strcpy(g_wifi.ssid, "test-ssid");
    strcpy(g_wifi.passphrase, "test-passphrase");
    g_wifi.security = IAP2_SEC_WPA2;
    g_wifi.channel = 6;
    fill_ident(&g_ident);
    iap2_link_default_params(&ap);
    phone_params(&pp);
    r = rig_new(&ap, &pp, 0);
    send_msg(&r->ph, IAP2_ID_START_IDENTIFICATION);
    pump(&r->acc, &r->ph, &r->a2p, &r->p2a);
    CHECK(last_id(&r->ph) == IAP2_ID_IDENTIFICATION_INFORMATION);
    {
        iap2_ident got_id;
        CHECK(iap2_ident_parse(r->ph.in[r->ph.nin - 1], r->ph.inlen[r->ph.nin - 1], &got_id) == 0);
        CHECK(!strcmp(got_id.model, g_ident.model) && got_id.wifi.carplay);
    }
    send_msg(&r->ph, IAP2_ID_IDENTIFICATION_ACCEPTED); /* phone side message of the same family, ignored by the accessory app */
    send_msg(&r->ph, IAP2_ID_REQUEST_ACC_WIFI_CONFIG);
    pump(&r->acc, &r->ph, &r->a2p, &r->p2a);
    CHECK(last_id(&r->ph) == IAP2_ID_ACC_WIFI_CONFIG);
    CHECK(iap2_wifi_parse_reply(r->ph.in[r->ph.nin - 1], r->ph.inlen[r->ph.nin - 1], &got) == 0);
    CHECK(!strcmp(got.ssid, "test-ssid") && !strcmp(got.passphrase, "test-passphrase") && got.security == IAP2_SEC_WPA2 && got.channel == 6);
    /* open network has no passphrase parameter; empty ssid refused */
    g_wifi.security = IAP2_SEC_NONE;
    CHECK(iap2_wifi_build_reply(&g_wifi, b, sizeof b) > 0);
    CHECK(iap2_wifi_parse_reply(b, (size_t)iap2_wifi_build_reply(&g_wifi, b, sizeof b), &got) == 0 && got.passphrase[0] == 0);
    g_wifi.ssid[0] = 0;
    CHECK(iap2_wifi_build_reply(&g_wifi, b, sizeof b) == -1);
    rig_free(r);
}

static void test_big_and_window(void)
{
    iap2_link_params ap, pp;
    rig *r;
    uint8_t big[3000];
    int i, sent = 0;
    printf("window limit and large payload\n");
    iap2_link_default_params(&ap);
    ap.max_outstanding = 2;
    phone_params(&pp);
    pp.max_outstanding = 2;
    r = rig_new(&ap, &pp, 0);
    memset(big, 0x5A, sizeof big);
    CHECK(iap2_link_send(&r->acc.l, 1, big, 2000, g_now) == 0);
    CHECK(iap2_link_send(&r->acc.l, 1, big, 2000, g_now) == 0);
    CHECK(iap2_link_send(&r->acc.l, 1, big, 2000, g_now) == IAP2_ERR_FULL);
    pump(&r->acc, &r->ph, &r->a2p, &r->p2a);
    CHECK(r->ph.nin == 2 && r->ph.inlen[0] == 2000);
    for (i = 0; i < 40; i++) { /* sequence numbers wrap past 255 */
        while (iap2_link_send(&r->acc.l, 1, big, 100, g_now) == IAP2_ERR_FULL)
            pump(&r->acc, &r->ph, &r->a2p, &r->p2a);
        sent++;
        pump(&r->acc, &r->ph, &r->a2p, &r->p2a);
        r->ph.nin = 0;
    }
    for (i = 0; i < 300; i++) {
        CHECK(iap2_link_send(&r->acc.l, 1, big, 10, g_now) == 0);
        pump(&r->acc, &r->ph, &r->a2p, &r->p2a);
    }
    CHECK(r->acc.l.send_seq == (uint8_t)(0x0F + 2 + sent + 300) && r->acc.l.win_count == 0);
    CHECK(iap2_link_send(&r->acc.l, 1, big, iap2_link_max_payload(&r->acc.l) + 1, g_now) == IAP2_ERR_SIZE);
    rig_free(r);
}

static void test_rst(void)
{
    iap2_link_params ap, pp;
    rig *r;
    printf("reset\n");
    iap2_link_default_params(&ap);
    phone_params(&pp);
    r = rig_new(&ap, &pp, 0);
    iap2_link_send_rst(&r->ph.l);
    pump(&r->acc, &r->ph, &r->a2p, &r->p2a);
    CHECK(iap2_link_get_state(&r->acc.l) == IAP2_LINK_DEAD && r->acc.last_why == IAP2_WHY_PEER_RST);
    /* a new sync works afterwards */
    iap2_link_start(&r->acc.l, g_now);
    pump(&r->acc, &r->ph, &r->a2p, &r->p2a);
    CHECK(iap2_link_get_state(&r->acc.l) == IAP2_LINK_UP);
    rig_free(r);
}

/* the link inside the AirPlay session: Wi-Fi (zero-ack) values, SYN every 500 ms without a limit, no retransmission, a detect
 * sequence on the live link ends it */
static void test_wifi_link(void)
{
    iap2_link_params ap, pp, q;
    node a;
    pipe_t *o = calloc(1, sizeof *o);
    rig *r;
    int i;
    printf("Wi-Fi (session link) profile\n");
    iap2_link_wifi_params(&ap);
    CHECK(ap.version == 1 && ap.max_outstanding == 4 && ap.max_pkt_len == 0xFFFF && ap.retrans_ms == 0 && ap.cumack_ms == 0 &&
          ap.max_retrans == 0 && ap.max_cumack == 0 && ap.n_sessions == 3);
    CHECK(ap.sess[0].id == 10 && ap.sess[0].type == 0 && ap.sess[0].version == 2 && ap.sess[1].type == 2 && ap.sess[2].type == 1);
    /* SYN resend: every 500 ms, no limit (60 s here) */
    node_init(&a, o, &ap, 9);
    iap2_link_set_syn_timing(&a.l, 500, 0);
    g_now = 0;
    iap2_link_detect_start(&a.l, 0);
    iap2_link_start(&a.l, 0);
    CHECK(o->cnt == 2 && o->n[0] == 6 && !memcmp(o->d[0], iap2_detect_seq, 6) && o->d[1][4] == IAP2_CTRL_SYN);
    CHECK(iap2_link_parse_syn(o->d[1] + 9, o->n[1] - 10, &q) == 0 && q.retrans_ms == 0 && q.max_retrans == 0 && q.max_cumack == 0);
    for (g_now = 10; g_now <= 2000; g_now += 10)
        iap2_link_poll(&a.l, g_now);
    CHECK(o->cnt == 2 + 4); /* 500, 1000, 1500, 2000 */
    o->cnt = 0;
    for (; g_now <= 62000; g_now += 10) {
        iap2_link_poll(&a.l, g_now);
        o->cnt = 0;
    }
    CHECK(iap2_link_get_state(&a.l) == IAP2_LINK_SYN_SENT && a.l.syn_tries == 1 + 124);
    /* the phone's own detect while we wait is swallowed (no echo in detect mode) */
    iap2_link_input(&a.l, iap2_detect_seq, 6, g_now);
    CHECK(o->cnt == 0 && iap2_link_get_state(&a.l) == IAP2_LINK_SYN_SENT);
    iap2_link_free(&a.l);
    free(o);

    /* both sides zero-ack (the phone mirrors our values; the session transport sets the flag): nothing is kept, the window
       never fills, nothing is resent */
    phone_params(&pp);
    r = rig_new(&ap, &pp, 0);
    r->acc.l.zero_ack = r->ph.l.zero_ack = 1;
    CHECK(iap2_link_get_state(&r->acc.l) == IAP2_LINK_UP && iap2_link_get_state(&r->ph.l) == IAP2_LINK_UP);
    CHECK(r->acc.l.neg.retrans_ms == 0 && r->acc.l.neg.max_retrans == 0 && r->ph.l.neg.retrans_ms == 0);
    r->p2a.drop_n = 1000; /* no acknowledgement ever reaches us */
    for (i = 0; i < 10; i++)
        CHECK(send_msg(&r->acc, IAP2_ID_IDENTIFICATION_ACCEPTED) == 0);
    CHECK(r->acc.l.win_count == 0);
    pump(&r->acc, &r->ph, &r->a2p, &r->p2a);
    CHECK(r->ph.nin == 10);
    advance(&r->acc, &r->ph, &r->a2p, &r->p2a, 10000);
    CHECK(r->acc.l.st_retrans == 0 && iap2_link_get_state(&r->acc.l) == IAP2_LINK_UP && r->ph.nin == 10);
    r->p2a.drop_n = 0;
    /* data from the phone is acknowledged at once (cumulative values 0) and delivered in order */
    CHECK(send_msg(&r->ph, IAP2_ID_START_IDENTIFICATION) == 0 && send_msg(&r->ph, IAP2_ID_REQUEST_AUTH_CERTIFICATE) == 0);
    pump(&r->acc, &r->ph, &r->a2p, &r->p2a);
    CHECK(r->acc.nin >= 2 && r->acc.l.recv_seq == r->ph.l.send_seq && r->acc.l.ack_sent == r->acc.l.recv_seq);
    /* a detect sequence on the live link: with restart_on_detect the link ends (the session starts a new one) */
    r->acc.l.restart_on_detect = 1;
    iap2_link_input(&r->acc.l, iap2_detect_seq, 6, g_now);
    CHECK(iap2_link_get_state(&r->acc.l) == IAP2_LINK_DEAD && r->acc.last_why == IAP2_WHY_PEER_DETECT);
    rig_free(r);
    /* with the flag but before any data (the echo of our own detect bytes right after sync) it is only counted */
    r = rig_new(&ap, &pp, 1);
    r->acc.l.restart_on_detect = 1;
    iap2_link_input(&r->acc.l, iap2_detect_seq, 6, g_now);
    CHECK(iap2_link_get_state(&r->acc.l) == IAP2_LINK_UP && r->acc.l.st_detect == 1);
    /* without the flag (the Bluetooth link) a detect on a link that carried data is only counted too */
    r->acc.l.restart_on_detect = 0;
    CHECK(send_msg(&r->ph, IAP2_ID_START_IDENTIFICATION) == 0);
    pump(&r->acc, &r->ph, &r->a2p, &r->p2a);
    iap2_link_input(&r->acc.l, iap2_detect_seq, 6, g_now);
    CHECK(iap2_link_get_state(&r->acc.l) == IAP2_LINK_UP && r->acc.l.st_detect >= 2 && r->acc.l.rx_data == 1); /* (two echoing test links
                                                                                                    bounce it while pumped) */
    rig_free(r);
    {
        iap2_link_params bt;
        iap2_link_bt_params(&bt);
        /* the phone proposes the Bluetooth values in its SYN: our SYN+ACK takes them, but with the session transport's flag our
           side stays fire-and-forget (TCP below is reliable): nothing kept, nothing resent */
        r = rig_new(&ap, &bt, 1);
        r->acc.l.zero_ack = 1;
        CHECK(iap2_link_get_state(&r->acc.l) == IAP2_LINK_UP && r->acc.l.neg.retrans_ms == 4000 && r->acc.l.neg.max_retrans == 4);
        r->a2p.drop_n = 1;
        CHECK(send_msg(&r->acc, IAP2_ID_IDENTIFICATION_ACCEPTED) == 0 && r->acc.l.win_count == 0);
        advance(&r->acc, &r->ph, &r->a2p, &r->p2a, 4600);
        CHECK(r->acc.l.st_retrans == 0 && r->acc.l.win_count == 0 && iap2_link_get_state(&r->acc.l) == IAP2_LINK_UP);
        rig_free(r);
        /* the same without the flag (session_link_profile = bt): retransmission works as on Bluetooth */
        r = rig_new(&ap, &bt, 1);
        r->a2p.drop_n = 1;
        CHECK(send_msg(&r->acc, IAP2_ID_IDENTIFICATION_ACCEPTED) == 0 && r->acc.l.win_count == 1);
        advance(&r->acc, &r->ph, &r->a2p, &r->p2a, 4600); /* resent at 4000 ms, acknowledged 500 ms later (cumulative ack) */
        CHECK(r->acc.l.st_retrans == 1 && r->acc.l.win_count == 0 && r->ph.nin == 1);
        rig_free(r);
        /* a Bluetooth link (no flag) whose peer proposes 0 retransmissions keeps the classic window: fire-and-forget is never
           taken from the negotiated values (as before the session link existed) */
        iap2_link_bt_params(&bt);
        r = rig_new(&bt, &ap, 1);
        CHECK(iap2_link_get_state(&r->acc.l) == IAP2_LINK_UP && r->acc.l.neg.retrans_ms == 0 && !r->acc.l.zero_ack);
        r->a2p.drop_n = 1000;
        r->p2a.drop_n = 1000;
        for (i = 0; i < 4; i++)
            CHECK(send_msg(&r->acc, IAP2_ID_IDENTIFICATION_ACCEPTED) == 0);
        CHECK(r->acc.l.win_count == 4 && send_msg(&r->acc, IAP2_ID_IDENTIFICATION_ACCEPTED) == IAP2_ERR_FULL);
        rig_free(r);
    }
    /* restart on a detect sequence: the bytes after it in the same input are not taken (they go to the next link) */
    r = rig_new(&ap, &pp, 1);
    r->acc.l.restart_on_detect = 1;
    CHECK(send_msg(&r->ph, IAP2_ID_START_IDENTIFICATION) == 0);
    pump(&r->acc, &r->ph, &r->a2p, &r->p2a);
    CHECK(r->acc.l.rx_data >= 1);
    {
        static const uint8_t synpl[] = {1, 4, 0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 10, 0, 2};
        uint8_t in[64], syn[48];
        int ns = iap2_build_packet(syn, sizeof syn, IAP2_CTRL_SYN, 0x40, 0, 0, synpl, sizeof synpl);
        size_t used;
        memcpy(in, iap2_detect_seq, 6);
        memcpy(in + 6, syn, (size_t)ns);
        used = iap2_link_input(&r->acc.l, in, 6 + (size_t)ns, g_now);
        CHECK(used == 6 && iap2_link_get_state(&r->acc.l) == IAP2_LINK_DEAD && r->acc.last_why == IAP2_WHY_PEER_DETECT);
        /* split: two bytes of the detect sequence in an earlier input, the rest with the SYN */
        rig_free(r);
        r = rig_new(&ap, &pp, 1);
        r->acc.l.restart_on_detect = 1;
        CHECK(send_msg(&r->ph, IAP2_ID_START_IDENTIFICATION) == 0);
        pump(&r->acc, &r->ph, &r->a2p, &r->p2a);
        CHECK(iap2_link_input(&r->acc.l, in, 2, g_now) == 2);
        used = iap2_link_input(&r->acc.l, in + 2, 4 + (size_t)ns, g_now);
        CHECK(used == 4 && iap2_link_get_state(&r->acc.l) == IAP2_LINK_DEAD);
    }
    rig_free(r);
}

static void test_route_guidance_ident(void)
{
    uint8_t b[PKMAX];
    iap2_ident a, c;
    iap2_msg_view m;
    iap2_param p, q;
    uint16_t v;
    int n, i;
    printf("route guidance component and 0x5200\n");
    fill_ident(&a);
    n = iap2_ident_build(&a, b, sizeof b);
    CHECK(n > 0 && iap2_msg_parse(b, (size_t)n, &m) == 0 && iap2_param_find(m.params, m.params_len, 30, &p) == 0);
    a.rg.present = 1;
    a.rg.id = 3;
    strcpy(a.rg.name, "Example Head Unit");
    for (i = 0; i < IAP2_RG_NLIMITS; i++)
        a.rg.limit[i] = (uint16_t)(i == 4 || i == 6 ? 50 : 128);
    n = iap2_ident_build(&a, b, sizeof b);
    CHECK(n > 0 && iap2_ident_parse(b, (size_t)n, &c) == 0);
    CHECK(c.rg.present && c.rg.id == 3 && !strcmp(c.rg.name, "Example Head Unit") && c.rg.limit[0] == 128 && c.rg.limit[4] == 50 &&
          c.rg.limit[6] == 50);
    CHECK(c.wifi.present && c.bt.present); /* the transport components are unchanged */
    /* param 30 is the last one, a group: 0 = id u16, 1 = name, 2..8 = u16 limits */
    iap2_msg_parse(b, (size_t)n, &m);
    CHECK(iap2_param_find(m.params, m.params_len, 30, &p) == 1);
    CHECK(iap2_param_find(p.data, p.len, 0, &q) == 1 && iap2_param_u16(&q, &v) == 0 && v == 3);
    CHECK(iap2_param_find(p.data, p.len, 8, &q) == 1 && q.len == 2 && iap2_param_find(p.data, p.len, 9, &q) == 0);
    /* StartRouteGuidanceUpdates: parameter 0 = the component id, flags 1..3 */
    n = iap2_route_guidance_start_build(3, b, sizeof b);
    CHECK(n > 0 && iap2_msg_parse(b, (size_t)n, &m) == 0 && m.id == 0x5200);
    CHECK(iap2_param_find(m.params, m.params_len, 0, &p) == 1 && iap2_param_u16(&p, &v) == 0 && v == 3);
    CHECK(iap2_param_find(m.params, m.params_len, 1, &p) == 1 && p.len == 0 && iap2_param_find(m.params, m.params_len, 3, &p) == 1 &&
          iap2_param_find(m.params, m.params_len, 4, &p) == 0);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    test_golden();
    test_sync(0);
    test_sync(1);
    test_detect();
    test_retransmit();
    test_syn_retry();
    test_checksum();
    test_msg();
    test_auth();
    test_ident();
    test_wifi();
    test_big_and_window();
    test_rst();
    test_wifi_link();
    test_route_guidance_ident();
    printf("\n%d checks, %d failed\n", g_checks, g_fail);
    printf(g_fail ? "FAILED\n" : "ALL TESTS PASSED\n");
    return g_fail ? 1 : 0;
}
