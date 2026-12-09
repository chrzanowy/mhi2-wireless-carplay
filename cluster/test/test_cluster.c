/* SPDX-License-Identifier: GPL-3.0-or-later */
/* In-process tests of cluster_rx and cluster_producer against the real contract library, a ring file in a temp dir and a real
   H.264 stream (made by run_tests.sh with ffmpeg). Usage: test_cluster <temp dir> <file.h264> */
#define _POSIX_C_SOURCE 200809L
#include "cluster_producer.h"
#include "cluster_rx.h"
#include "phonelib.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static int n_ok, n_fail;
#define CHECK(c, ...) do { if (c) n_ok++; else { n_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static const char *TMP;
static h264_stream H;
static const uint8_t KEY[32] = { 0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87, 0x98, 0xa9, 0xba, 0xcb, 0xdc, 0xed, 0xfe, 0x0f,
                                 0x01, 0x12, 0x23, 0x34, 0x45, 0x56, 0x67, 0x78, 0x89, 0x9a, 0xab, 0xbc, 0xcd, 0xde, 0xef, 0xf0 };
static uint8_t RECBUF[CLUSTER_RX_REC_MAX + 0x100000];

/* ---------------------------------------------------------------- stream builder (the phone) */
typedef struct { uint8_t *b; size_t n, cap; } bytes;
static void put(bytes *o, const uint8_t *p, size_t n)
{
    if (o->n + n > o->cap) { o->cap = (o->n + n) * 2; o->b = realloc(o->b, o->cap); }
    memcpy(o->b + o->n, p, n);
    o->n += n;
}
static void rec(bytes *o, screen_dir *d, unsigned op, uint64_t ntp, const uint8_t *body, size_t len)
{
    int r = phone_record(d, op, ntp, body, len, RECBUF, sizeof RECBUF);
    if (r < 0) { printf("seal failed\n"); exit(1); }
    put(o, RECBUF, (size_t)r);
}
static uint64_t NTP0 = ((uint64_t)3970000000u << 32) | 0x12345678u;
static uint64_t ts_of(size_t i) { return NTP0 + i * PHONE_NTP_STEP; }

/* ---------------------------------------------------------------- event recorder */
typedef struct { int type, err, fatal, key; size_t len; uint64_t ntp; uint8_t *data; } evrec;
typedef struct { evrec v[4096]; size_t n; } evlog;
static void ev_cb(void *ctx, const cluster_rx_event *e)
{
    evlog *l = ctx;
    evrec *r;
    if (l->n >= 4096) return;
    r = &l->v[l->n++];
    r->type = e->type; r->err = e->err; r->fatal = e->fatal; r->key = e->keyframe; r->len = e->len; r->ntp = e->ntp;
    r->data = NULL;
    if (e->data && e->len) { r->data = malloc(e->len); memcpy(r->data, e->data, e->len); }
}
static void ev_free(evlog *l) { for (size_t i = 0; i < l->n; i++) free(l->v[i].data); l->n = 0; }

static cluster_rx RX;
static void feed_chunked(cluster_rx *rx, const bytes *s, size_t chunk, cluster_rx_cb cb, void *ctx)
{
    for (size_t off = 0; off < s->n; off += chunk) {
        size_t k = s->n - off < chunk ? s->n - off : chunk;
        cluster_rx_feed(rx, s->b + off, k, cb, ctx);
    }
}

/* ---------------------------------------------------------------- rx tests */
static void t_rx_basic(void)
{
    static const size_t chunks[] = { 1, 7, 128, 129, 4096, 65536, (size_t)-1 };
    bytes s = { 0 };
    screen_dir d;
    size_t nf = H.n < 45 ? H.n : 45;
    uint8_t junk[5] = { 1, 2, 3, 4, 5 };
    screen_dir_init(&d, KEY);
    rec(&s, &d, SCREEN_OP_CONFIG, 0, H.avcc, H.avcc_len);
    rec(&s, &d, SCREEN_OP_KEEPALIVE, 0, NULL, 0);
    for (size_t i = 0; i < nf; i++) rec(&s, &d, SCREEN_OP_FRAME, ts_of(i), H.au[i], H.au_len[i]);
    rec(&s, &d, SCREEN_OP_KEEPALIVE, 0, junk, sizeof junk);   /* keep-alive with a body */
    for (size_t c = 0; c < sizeof chunks / sizeof chunks[0]; c++) {
        static evlog l;
        int bad = 0;
        cluster_rx_init(&RX, KEY);
        feed_chunked(&RX, &s, chunks[c] == (size_t)-1 ? s.n : chunks[c], ev_cb, &l);
        CHECK(l.n == nf + 3, "rx chunk %zu: %zu events, want %zu", chunks[c], l.n, nf + 3);
        if (l.n == nf + 3) {
            CHECK(l.v[0].type == CRX_EV_CONFIG && l.v[0].len == H.avcc_len && !memcmp(l.v[0].data, H.avcc, H.avcc_len), "config event");
            CHECK(l.v[1].type == CRX_EV_KEEPALIVE, "keepalive event");
            for (size_t i = 0; i < nf; i++) {
                evrec *e = &l.v[2 + i];
                if (e->type != CRX_EV_FRAME || e->len != H.au_len[i] || memcmp(e->data, H.au[i], e->len) || e->ntp != ts_of(i)
                    || e->key != H.key[i]) bad++;
            }
            CHECK(bad == 0, "rx chunk %zu: %d frames differ (bytes, ts or keyframe)", chunks[c], bad);
            CHECK(l.v[nf + 2].type == CRX_EV_KEEPALIVE, "keepalive with body");
        }
        CHECK(RX.st.frames == nf && RX.st.keepalives == 2 && RX.st.configs == 1 && RX.st.unknown == 0 && RX.st.bytes == s.n,
              "rx stats chunk %zu", chunks[c]);
        ev_free(&l);
    }
    {
        int keys = 0;
        for (size_t i = 0; i < H.n; i++) keys += H.key[i];
        CHECK(H.key[0] == 1 && keys >= 2, "test stream: first AU is IDR, %d IDRs", keys);
    }
    free(s.b);
}

static void t_rx_badtag(void)
{
    static evlog l;
    bytes s = { 0 };
    screen_dir d;
    size_t cut;
    int r;
    screen_dir_init(&d, KEY);
    rec(&s, &d, SCREEN_OP_CONFIG, 0, H.avcc, H.avcc_len);
    rec(&s, &d, SCREEN_OP_FRAME, ts_of(0), H.au[0], H.au_len[0]);
    cut = s.n;
    rec(&s, &d, SCREEN_OP_FRAME, ts_of(1), H.au[1], H.au_len[1]);
    rec(&s, &d, SCREEN_OP_FRAME, ts_of(2), H.au[2], H.au_len[2]);
    s.b[cut + SCREEN_HDR + 3] ^= 1;                           /* ciphertext of frame 1 */
    cluster_rx_init(&RX, KEY);
    r = cluster_rx_feed(&RX, s.b, s.n, ev_cb, &l);
    CHECK(r == CRX_E_TAG, "bad tag returns CRX_E_TAG (%d)", r);
    CHECK(l.n == 3 && l.v[2].type == CRX_EV_ERROR && l.v[2].fatal && l.v[2].err == CRX_E_TAG, "bad tag: config, frame, fatal error (%zu)", l.n);
    r = cluster_rx_feed(&RX, s.b, 200, ev_cb, &l);
    CHECK(r == CRX_E_TAG && l.n == 3, "dead stream stays dead and silent");
    ev_free(&l);
    /* header (AAD) changed: also a bad tag */
    s.b[cut + SCREEN_HDR + 3] ^= 1;
    s.b[cut + 9] ^= 0x80;
    cluster_rx_init(&RX, KEY);
    r = cluster_rx_feed(&RX, s.b, s.n, ev_cb, &l);
    CHECK(r == CRX_E_TAG && l.n == 3, "changed timestamp in the header = bad tag");
    ev_free(&l);
    /* wrong key */
    {
        uint8_t k2[32];
        memcpy(k2, KEY, 32); k2[31] ^= 1;
        cluster_rx_init(&RX, k2);
        r = cluster_rx_feed(&RX, s.b, s.n, ev_cb, &l);
        CHECK(r == CRX_E_TAG && l.n == 2 && l.v[0].type == CRX_EV_CONFIG, "wrong key: config is clear, first frame = bad tag");
        ev_free(&l);
    }
    free(s.b);
}

static void t_rx_sizes(void)
{
    static evlog l;
    bytes s = { 0 };
    screen_dir d;
    uint8_t *big = calloc(1, CLUSTER_RX_MAX_PLAIN + 64);
    uint8_t hdr[SCREEN_HDR];
    int r;
    /* oversized frame: skipped, the next frame still opens (nonce advanced) */
    big[0] = 0; big[1] = 0; big[2] = 0; big[3] = 5; big[4] = 0x65;
    screen_dir_init(&d, KEY);
    rec(&s, &d, SCREEN_OP_CONFIG, 0, H.avcc, H.avcc_len);
    rec(&s, &d, SCREEN_OP_FRAME, ts_of(0), H.au[0], H.au_len[0]);
    rec(&s, &d, SCREEN_OP_FRAME, ts_of(1), big, CLUSTER_RX_MAX_PLAIN + 1);
    rec(&s, &d, SCREEN_OP_FRAME, ts_of(2), H.au[2], H.au_len[2]);
    rec(&s, &d, SCREEN_OP_CONFIG, 0, big, CLUSTER_RX_MAX_PLAIN + SCREEN_TAG + 1);   /* oversized clear record (a config) */
    rec(&s, &d, SCREEN_OP_FRAME, ts_of(3), H.au[3], H.au_len[3]);                   /* dropped: its avcC was refused */
    rec(&s, &d, SCREEN_OP_CONFIG, 0, H.avcc, H.avcc_len);
    rec(&s, &d, SCREEN_OP_FRAME, ts_of(4), H.au[4], H.au_len[4]);
    cluster_rx_init(&RX, KEY);
    feed_chunked(&RX, &s, 1000, ev_cb, &l);
    CHECK(l.n == 7, "oversize: %zu events", l.n);
    if (l.n == 7) {
        CHECK(l.v[2].type == CRX_EV_ERROR && l.v[2].err == CRX_E_OVERSIZE && !l.v[2].fatal, "oversize non-fatal");
        CHECK(l.v[3].type == CRX_EV_FRAME && l.v[3].ntp == ts_of(2) && l.v[3].len == H.au_len[2], "frame after oversize opens");
        CHECK(l.v[4].type == CRX_EV_ERROR && l.v[4].err == CRX_E_OVERSIZE, "oversized clear record skipped");
        CHECK(l.v[5].type == CRX_EV_CONFIG, "frame after the oversized config dropped, then the valid config");
        CHECK(l.v[6].type == CRX_EV_FRAME && l.v[6].ntp == ts_of(4), "frame after the valid config");
    }
    CHECK(RX.st.oversize == 2 && RX.st.drop_cfg == 1 && RX.st.cfg_refused == 1 && RX.st.bytes == s.n,
          "oversize counted, every byte consumed");
    ev_free(&l);
    free(s.b);
    /* the largest body that fits is accepted */
    memset(&s, 0, sizeof s);
    {
        size_t m = CLUSTER_RX_MAX_PLAIN;
        uint32_t nl = (uint32_t)(m - 4);
        memset(big, 0x11, m);
        big[0] = (uint8_t)(nl >> 24); big[1] = (uint8_t)(nl >> 16); big[2] = (uint8_t)(nl >> 8); big[3] = (uint8_t)nl; big[4] = 0x65;
        screen_dir_init(&d, KEY);
        rec(&s, &d, SCREEN_OP_FRAME, 1, big, m);
        cluster_rx_init(&RX, KEY);
        cluster_rx_feed(&RX, s.b, s.n, ev_cb, &l);
        CHECK(l.n == 1 && l.v[0].type == CRX_EV_FRAME && l.v[0].len == m && l.v[0].key == 1, "a 256 KiB frame passes");
        ev_free(&l);
        free(s.b);
    }
    /* bodySize above SCREEN_MAX_BODY: fatal */
    memset(hdr, 0, sizeof hdr);
    hdr[0] = 0xff; hdr[1] = 0xff; hdr[2] = 0xff; hdr[3] = 0x7f;
    cluster_rx_init(&RX, KEY);
    r = cluster_rx_feed(&RX, hdr, sizeof hdr, ev_cb, &l);
    CHECK(r == CRX_E_LEN && l.n == 1 && l.v[0].fatal && l.v[0].err == CRX_E_LEN, "impossible length is fatal");
    ev_free(&l);
    /* malformed payloads: not fatal */
    memset(&s, 0, sizeof s);
    {
        uint8_t badf[8] = { 0, 0, 0, 9, 0x65, 1, 2, 3 };       /* NAL length beyond the end */
        uint8_t badc[6] = { 1, 66, 0, 30, 0xff, 0xe1 };        /* avcC cut short */
        uint8_t forb[6] = { 0, 0, 0, 2, 0xe5, 0 };             /* forbidden_zero_bit */
        uint8_t zero[4] = { 0, 0, 0, 0 };
        screen_dir_init(&d, KEY);
        rec(&s, &d, SCREEN_OP_CONFIG, 0, badc, sizeof badc);
        rec(&s, &d, SCREEN_OP_CONFIG, 0, H.avcc, H.avcc_len);
        rec(&s, &d, SCREEN_OP_FRAME, 1, badf, sizeof badf);
        rec(&s, &d, SCREEN_OP_FRAME, 2, forb, sizeof forb);
        rec(&s, &d, SCREEN_OP_FRAME, 3, zero, sizeof zero);
        rec(&s, &d, SCREEN_OP_FRAME, 4, NULL, 0);
        rec(&s, &d, SCREEN_OP_FRAME, ts_of(0), H.au[0], H.au_len[0]);
        cluster_rx_init(&RX, KEY);
        r = cluster_rx_feed(&RX, s.b, s.n, ev_cb, &l);
        CHECK(r == 0 && l.n == 7, "malformed: %zu events, r=%d", l.n, r);
        if (l.n == 7) {
            int ok = 1;
            for (int i = 0; i < 6; i++) if (i != 1 && !(l.v[i].type == CRX_EV_ERROR && l.v[i].err == CRX_E_MALFORMED && !l.v[i].fatal)) ok = 0;
            CHECK(ok && l.v[1].type == CRX_EV_CONFIG, "malformed config/frames reported, not fatal");
            CHECK(l.v[6].type == CRX_EV_FRAME && l.v[6].len == H.au_len[0], "good frame after malformed ones");
        }
        CHECK(RX.st.malformed == 5, "malformed counted (%llu)", RX.st.malformed);
        ev_free(&l);
        free(s.b);
    }
    /* 2-byte NAL lengths from the avcC are honoured */
    {
        uint8_t c2[64];
        uint8_t f2[7] = { 0, 3, 0x65, 0x88, 0x80, 0, 0 };
        f2[5] = 0; f2[6] = 0;
        memcpy(c2, H.avcc, H.avcc_len);
        c2[4] = 0xfd;                                           /* length size 2 */
        memset(&s, 0, sizeof s);
        screen_dir_init(&d, KEY);
        rec(&s, &d, SCREEN_OP_CONFIG, 0, c2, H.avcc_len);
        rec(&s, &d, SCREEN_OP_FRAME, 1, f2, 5);
        cluster_rx_init(&RX, KEY);
        cluster_rx_feed(&RX, s.b, s.n, ev_cb, &l);
        CHECK(l.n == 2 && l.v[1].type == CRX_EV_FRAME && l.v[1].key == 1 && RX.nal_len == 2, "NAL length 2");
        ev_free(&l);
        free(s.b);
    }
    free(big);
}

/* an unknown opcode ends the stream (it may have used a nonce): small body, large body, in any chunking */
static void t_rx_opcode(void)
{
    static const size_t chunks[] = { 1, 100, 4096, (size_t)-1 };
    static const unsigned ops[] = { 3, 7, 255 };
    uint8_t *body = calloc(1, CLUSTER_RX_MAX_PLAIN + 64);
    for (size_t o = 0; o < sizeof ops / sizeof ops[0]; o++) {
        for (int big = 0; big < 2; big++) {
            bytes s = { 0 };
            screen_dir d;
            screen_dir_init(&d, KEY);
            rec(&s, &d, SCREEN_OP_CONFIG, 0, H.avcc, H.avcc_len);
            rec(&s, &d, SCREEN_OP_FRAME, ts_of(0), H.au[0], H.au_len[0]);
            rec(&s, &d, ops[o], 0, body, big ? CLUSTER_RX_MAX_PLAIN + 40 : 40);   /* >= 16 bytes: could be a sealed body */
            rec(&s, &d, SCREEN_OP_FRAME, ts_of(1), H.au[1], H.au_len[1]);
            for (size_t c = 0; c < sizeof chunks / sizeof chunks[0]; c++) {
                static evlog l;
                int r = 0;
                cluster_rx_init(&RX, KEY);
                for (size_t off = 0, ch = chunks[c] == (size_t)-1 ? s.n : chunks[c]; off < s.n; off += ch)
                    r = cluster_rx_feed(&RX, s.b + off, s.n - off < ch ? s.n - off : ch, ev_cb, &l);
                CHECK(r == CRX_E_OPCODE && l.n == 3 && l.v[0].type == CRX_EV_CONFIG && l.v[1].type == CRX_EV_FRAME
                      && l.v[2].type == CRX_EV_ERROR && l.v[2].err == CRX_E_OPCODE && l.v[2].fatal && RX.st.unknown == 1,
                      "opcode %u (%s body, chunk %zu): fatal, nothing after it (%zu events, r=%d)", ops[o], big ? "large" : "small",
                      chunks[c], l.n, r);
                ev_free(&l);
            }
            free(s.b);
        }
    }
    free(body);
}

/* an avcC above 4096 bytes (what the producer can cache): refused, frames dropped until a valid config, then they pass */
static void t_rx_cfg_size(void)
{
    static evlog l;
    static uint8_t c1[CLUSTER_RX_CFG_MAX + 1];
    bytes s = { 0 };
    screen_dir d;
    size_t k1 = 0;
    int r;
    for (size_t i = 1; i < H.n; i++) if (H.key[i]) { k1 = i; break; }
    memset(c1, 0, sizeof c1);
    memcpy(c1, H.avcc, H.avcc_len);                       /* a valid avcC with trailing bytes: only the size is wrong */
    CHECK(cluster_avcc_config_ok(c1, sizeof c1, NULL), "test avcC of 4097 bytes is otherwise valid");
    screen_dir_init(&d, KEY);
    rec(&s, &d, SCREEN_OP_CONFIG, 0, H.avcc, H.avcc_len);
    rec(&s, &d, SCREEN_OP_FRAME, ts_of(0), H.au[0], H.au_len[0]);
    rec(&s, &d, SCREEN_OP_CONFIG, 0, c1, sizeof c1);      /* refused */
    rec(&s, &d, SCREEN_OP_FRAME, ts_of(1), H.au[1], H.au_len[1]);
    rec(&s, &d, SCREEN_OP_FRAME, ts_of(2), H.au[2], H.au_len[2]);
    rec(&s, &d, SCREEN_OP_KEEPALIVE, 0, NULL, 0);
    rec(&s, &d, SCREEN_OP_CONFIG, 0, c1, CLUSTER_RX_CFG_MAX); /* exactly 4096: accepted */
    rec(&s, &d, SCREEN_OP_FRAME, ts_of(k1), H.au[k1], H.au_len[k1]);
    cluster_rx_init(&RX, KEY);
    r = cluster_rx_feed(&RX, s.b, s.n, ev_cb, &l);
    CHECK(r == 0 && l.n == 6, "config size: %zu events, r=%d", l.n, r);
    if (l.n == 6) {
        CHECK(l.v[2].type == CRX_EV_ERROR && l.v[2].err == CRX_E_CFG_SIZE && !l.v[2].fatal, "4097-byte avcC refused, not fatal");
        CHECK(l.v[3].type == CRX_EV_KEEPALIVE, "frames after the refused avcC dropped (no events)");
        CHECK(l.v[4].type == CRX_EV_CONFIG && l.v[4].len == CLUSTER_RX_CFG_MAX, "4096-byte avcC accepted");
        CHECK(l.v[5].type == CRX_EV_FRAME && l.v[5].ntp == ts_of(k1), "frames pass again after a valid avcC");
    }
    CHECK(RX.st.cfg_refused == 1 && RX.st.drop_cfg == 2 && RX.st.frames == 2, "counted: refused 1, dropped 2 (%llu %llu)",
          RX.st.cfg_refused, RX.st.drop_cfg);
    ev_free(&l);
    free(s.b);
}

/* ---------------------------------------------------------------- ring reader (contract read rules) */
typedef struct { uint32_t type, size, flags, fno; uint64_t ts; uint8_t *data; } slotrec;
typedef struct { pmcp_ring_map m; uint32_t W, gen; slotrec v[1024]; size_t n; unsigned overruns; } reader;

static void rd_open(reader *r, const char *path)
{
    memset(r, 0, sizeof *r);
    if (pmcp_ring_open(&r->m, path, 0) != PMCP_OK) { printf("reader: cannot open the ring\n"); exit(1); }
    r->W = r->m.ring->write_sequence + 1;
    r->gen = r->m.ring->generation;
}
static void rd_drain(reader *r)
{
    pmcp_ring *g = r->m.ring;
    if (g->generation != r->gen) { r->gen = g->generation; }
    while (r->W <= g->write_sequence) {
        pmcp_ring_slot *s = &g->slots[(r->W - 1u) & (PMCP_RING_SLOT_COUNT - 1u)];
        if (s->seq > r->W) { r->overruns++; r->W = s->seq; continue; }
        if (s->seq != r->W) break;
        if (r->n < 1024) {
            slotrec *x = &r->v[r->n++];
            x->type = s->type; x->size = s->size; x->flags = s->flags; x->fno = s->frame_no;
            x->ts = (uint64_t)s->ts_hi << 32 | s->ts_lo;
            x->data = malloc(s->size);
            memcpy(x->data, s->data, s->size);
        }
        r->W++;
    }
}
static void rd_close(reader *r)
{
    for (size_t i = 0; i < r->n; i++) free(r->v[i].data);
    pmcp_ring_close(&r->m);
}

/* ---------------------------------------------------------------- producer fixture */
typedef struct {
    char dir[512], ring[512], idr[512];
    cluster_producer cp;
    cluster_rx rx;
    uint64_t vclock;
    int kf_calls;
    char kf_why[32];
    int log_no_cfg, log_lines, log_hex;
    reader rd;
} fix;

static void fx_log(void *c, int level, const char *msg)
{
    fix *f = c;
    (void)level;
    f->log_lines++;
    if (strstr(msg, "before the first config")) f->log_no_cfg++;
    if (strstr(msg, "avcC was (") || strstr(msg, "avcC now (")) f->log_hex++;
    if (getenv("CLUSTER_TEST_VERBOSE")) printf("  log: %s\n", msg);
}
static void fx_kf(void *c, const char *why) { fix *f = c; f->kf_calls++; snprintf(f->kf_why, sizeof f->kf_why, "%s", why); }
static uint64_t fx_now(void *c) { return ((fix *)c)->vclock; }

static void fx_ev(void *c, const cluster_rx_event *e)
{
    fix *f = c;
    if (e->type == CRX_EV_CONFIG) cluster_producer_config(&f->cp, e->data, e->len);
    else if (e->type == CRX_EV_FRAME) cluster_producer_frame(&f->cp, e->data, e->len, e->ntp, e->keyframe);
    else if (e->type == CRX_EV_ERROR && !e->fatal && e->err != CRX_E_OPCODE) cluster_producer_stream_error(&f->cp, "stream-error");
}

static fix *fx_new(const char *name, int virtual_clock)
{
    static int seq;
    fix *f = calloc(1, sizeof *f);
    cluster_producer_cfg c;
    pmcp_ring_map m;
    snprintf(f->dir, sizeof f->dir, "%s/%s-%d/most-src", TMP, name, ++seq);
    {
        char base[512];
        snprintf(base, sizeof base, "%s/%s-%d", TMP, name, seq);
        mkdir(base, 0755);
        snprintf(f->ring, sizeof f->ring, "%s/ring.bin", base);
        snprintf(f->idr, sizeof f->idr, "%s/idr.request", base);
    }
    /* the consumer's job, done here with the library's create helper (tests only) */
    if (pmcp_ring_open(&m, f->ring, 1) != PMCP_OK) { printf("cannot create ring\n"); exit(1); }
    pmcp_ring_close(&m);
    memset(&c, 0, sizeof c);
    c.src_dir = f->dir; c.ring_path = f->ring; c.idr_path = f->idr;
    c.create_ring = 0;                      /* the producer opens the existing ring, as on the unit */
    c.want_keyframe = fx_kf;
    c.log = fx_log;
    c.now_ms = virtual_clock ? fx_now : NULL;
    c.ctx = f;
    f->vclock = 100000;
    cluster_producer_init(&f->cp, &c);
    cluster_producer_new_stream(&f->cp);
    cluster_rx_init(&f->rx, KEY);
    rd_open(&f->rd, f->ring);
    return f;
}
static void fx_free(fix *f) { cluster_producer_stop(&f->cp, "done"); rd_close(&f->rd); free(f); }

/* sealed records for AUs [a, b) */
static void fx_send(fix *f, screen_dir *d, size_t a, size_t b)
{
    bytes s = { 0 };
    for (size_t i = a; i < b; i++) rec(&s, d, SCREEN_OP_FRAME, ts_of(i), H.au[i], H.au_len[i]);
    for (size_t off = 0; off < s.n; off += 3000) {
        size_t k = s.n - off < 3000 ? s.n - off : 3000;
        cluster_rx_feed(&f->rx, s.b + off, k, fx_ev, f);
        rd_drain(&f->rd);
    }
    free(s.b);
}
static void fx_config(fix *f, screen_dir *d)
{
    bytes s = { 0 };
    rec(&s, d, SCREEN_OP_CONFIG, 0, H.avcc, H.avcc_len);
    cluster_rx_feed(&f->rx, s.b, s.n, fx_ev, f);
    rd_drain(&f->rd);
    free(s.b);
}
static size_t next_key(size_t from) { for (size_t i = from; i < H.n; i++) if (H.key[i]) return i; return H.n; }

/* ---------------------------------------------------------------- producer tests */
static void t_e2e(void)
{
    fix *f = fx_new("e2e", 0);
    screen_dir d;
    pmcp_session se;
    pmcp_owner ow;
    int bad = 0;
    char p[600], line[300];
    screen_dir_init(&d, KEY);
    CHECK(cluster_producer_start(&f->cp) == CP_OK, "start");
    CHECK(pmcp_owner_read(f->dir, &ow) == PMCP_OK && !strcmp(ow.src, "wireless") && ow.pid == (unsigned long)getpid()
          && ow.kind == PMCP_KIND_IN, "owner src=wireless kind=in, our pid");
    CHECK(pmcp_session_read(f->dir, "wireless", &se) == PMCP_OK && se.start == 1 && se.gen == ow.gen && se.pid == (unsigned long)getpid()
          && !strcmp(se.reason, "start"), "wireless.session state=start with the owner gen");
    snprintf(p, sizeof p, "%s/wireless.session", f->dir);
    CHECK(pmcp_read_line(p, line, sizeof line) == PMCP_OK && !strncmp(line, "v=1 state=start gen=", 20) && strlen(line) < PMCP_MOST_LINE_MAX,
          "session line format: %s", line);
    {
        bytes s = { 0 };
        rec(&s, &d, SCREEN_OP_CONFIG, 0, H.avcc, H.avcc_len);
        rec(&s, &d, SCREEN_OP_KEEPALIVE, 0, NULL, 0);
        for (size_t i = 0; i < H.n; i++) {
            rec(&s, &d, SCREEN_OP_FRAME, ts_of(i), H.au[i], H.au_len[i]);
            if (i % 10 == 9) rec(&s, &d, SCREEN_OP_KEEPALIVE, ts_of(i), NULL, 0);
        }
        for (size_t off = 0; off < s.n; off += 777) {
            size_t k = s.n - off < 777 ? s.n - off : 777;
            cluster_rx_feed(&f->rx, s.b + off, k, fx_ev, f);
            cluster_producer_tick(&f->cp);
            rd_drain(&f->rd);
        }
        free(s.b);
    }
    CHECK(f->rd.n == H.n + 1 && f->rd.overruns == 0, "ring: %zu slots, want %zu (1 avcC + frames)", f->rd.n, H.n + 1);
    if (f->rd.n == H.n + 1) {
        slotrec *c = &f->rd.v[0];
        CHECK(c->type == PMCP_RING_TYPE_CONFIG && c->size == H.avcc_len && !memcmp(c->data, H.avcc, H.avcc_len), "type-1 avcC first");
        for (size_t i = 0; i < H.n; i++) {
            slotrec *x = &f->rd.v[1 + i];
            if (x->type != PMCP_RING_TYPE_FRAME || x->size != H.au_len[i] || memcmp(x->data, H.au[i], x->size) || x->ts != ts_of(i)
                || (int)(x->flags & PMCP_RING_FLAG_KEY) != H.key[i] || x->fno != (uint32_t)(i + 1)) bad++;
        }
        CHECK(bad == 0, "%d ring frames differ (order, bytes, timestamp, keyframe hint, frame_no)", bad);
    }
    CHECK(f->kf_calls == 0, "no keyframe request when the stream starts with config + IDR (%d)", f->kf_calls);
    CHECK(f->cp.st.frames_out == H.n && f->cp.st.drop_wait_key == 0 && f->cp.st.drop_no_config == 0, "no drops");
    cluster_producer_stop(&f->cp, "done");
    CHECK(pmcp_session_read(f->dir, "wireless", &se) == PMCP_OK && se.start == 0 && se.gen == ow.gen && !strcmp(se.reason, "done"),
          "session stop reason=done");
    CHECK(pmcp_read_line(p, line, sizeof line) == PMCP_OK && !strncmp(line, "v=1 state=stop gen=", 19), "stop line format: %s", line);
    CHECK(pmcp_owner_read(f->dir, &ow) == PMCP_E_NOENT, "owner released");
    fx_free(f);
}

static void t_before_config_and_wait_key(void)
{
    fix *f = fx_new("prekey", 1);
    screen_dir d;
    size_t k1 = next_key(1), k2;
    screen_dir_init(&d, KEY);
    CHECK(cluster_producer_start(&f->cp) == CP_OK, "start");
    fx_send(f, &d, 0, 3);                                 /* 3 frames before any config */
    CHECK(f->cp.st.drop_no_config == 3 && f->log_no_cfg == 1 && f->rd.n == 0, "frames before config dropped, one log line (%d)", f->log_no_cfg);
    fx_config(f, &d);
    CHECK(f->rd.n == 1 && f->rd.v[0].type == PMCP_RING_TYPE_CONFIG, "config published");
    fx_send(f, &d, 3, k1 + 1);                            /* P frames, then the next IDR */
    CHECK(f->cp.st.drop_wait_key == k1 - 3, "non-IDR frames dropped while waiting (%llu)", f->cp.st.drop_wait_key);
    CHECK(f->kf_calls == 1 && !strcmp(f->kf_why, "wait-keyframe"), "one keyframe request (%d %s)", f->kf_calls, f->kf_why);
    CHECK(f->rd.n == 2 && f->rd.v[1].type == PMCP_RING_TYPE_FRAME && (f->rd.v[1].flags & 1) && f->rd.v[1].ts == ts_of(k1),
          "first ring frame is the IDR");
    k2 = next_key(k1 + 1);
    fx_send(f, &d, k1 + 1, k2);
    CHECK(f->rd.n == 2 + (k2 - k1 - 1) && f->kf_calls == 1, "P frames after the IDR pass");
    fx_free(f);
}

static void t_generation(void)
{
    fix *f = fx_new("gen", 1);
    screen_dir d;
    size_t k1 = next_key(1), k2 = next_key(k1 + 1), n0;
    screen_dir_init(&d, KEY);
    CHECK(cluster_producer_start(&f->cp) == CP_OK, "start");
    fx_config(f, &d);
    fx_send(f, &d, 0, k1 + 3);
    n0 = f->rd.n;
    CHECK(n0 == 1 + k1 + 3, "before bump: %zu slots", n0);
    f->rd.m.ring->generation++;                            /* the consumer restarted */
    f->vclock += 5000;
    fx_send(f, &d, k1 + 3, k2);                            /* P frames: dropped */
    CHECK(f->rd.n == n0, "nothing written after the bump until a keyframe");
    CHECK(f->kf_calls == 1 && !strcmp(f->kf_why, "ring-generation") && f->cp.st.gen_changes == 1, "one keyframe request (%d)", f->kf_calls);
    fx_send(f, &d, k2, k2 + 2);
    CHECK(f->rd.n == n0 + 3, "avcC + IDR + P after the bump (%zu)", f->rd.n - n0);
    if (f->rd.n == n0 + 3) {
        CHECK(f->rd.v[n0].type == PMCP_RING_TYPE_CONFIG && f->rd.v[n0].size == H.avcc_len && !memcmp(f->rd.v[n0].data, H.avcc, H.avcc_len),
              "avcC re-sent before the next frame");
        CHECK(f->rd.v[n0 + 1].type == PMCP_RING_TYPE_FRAME && f->rd.v[n0 + 1].ts == ts_of(k2) && (f->rd.v[n0 + 1].flags & 1), "then the IDR");
    }
    fx_free(f);
}

static void touch(const char *p) { FILE *x = fopen(p, "w"); if (x) fclose(x); }
static int exists(const char *p) { struct stat st; return stat(p, &st) == 0; }

static void t_idr_file(void)
{
    fix *f = fx_new("idr", 1);
    screen_dir d;
    size_t k1 = next_key(1);
    screen_dir_init(&d, KEY);
    touch(f->idr);
    cluster_producer_tick(&f->cp);
    CHECK(f->kf_calls == 0 && exists(f->idr), "IDR file left alone while not owning the ring");
    CHECK(cluster_producer_start(&f->cp) == CP_OK, "start");
    fx_config(f, &d);
    fx_send(f, &d, 0, 2);
    cluster_producer_tick(&f->cp);
    CHECK(f->kf_calls == 1 && !strcmp(f->kf_why, "consumer") && !exists(f->idr), "IDR file: callback once, file consumed");
    cluster_producer_tick(&f->cp);
    CHECK(f->kf_calls == 1, "no second call without a new file");
    f->vclock += 100;
    touch(f->idr);
    cluster_producer_tick(&f->cp);
    CHECK(f->kf_calls == 1 && !exists(f->idr) && f->cp.kf_pending, "second file within 1 s: consumed, request held");
    f->vclock += 899;
    cluster_producer_tick(&f->cp);
    CHECK(f->kf_calls == 1, "still inside the window");
    f->vclock += 1;
    cluster_producer_tick(&f->cp);
    CHECK(f->kf_calls == 2, "held request fires when the window ends (%d)", f->kf_calls);
    /* a keyframe that arrives inside the window answers a held request */
    f->vclock += 10;
    touch(f->idr);
    cluster_producer_tick(&f->cp);
    fx_send(f, &d, 2, k1 + 1);
    f->vclock += 2000;
    cluster_producer_tick(&f->cp);
    CHECK(f->kf_calls == 2 && !f->cp.kf_pending && f->cp.st.idr_files == 3, "keyframe answered the held request (%d)", f->kf_calls);
    /* burst of files: at most one call per second */
    for (int i = 0; i < 50; i++) { touch(f->idr); cluster_producer_tick(&f->cp); f->vclock += 20; }
    CHECK(f->kf_calls == 3, "50 files in 1 s: one call (%d)", f->kf_calls - 2);
    fx_free(f);
}

/* keyframe_frames: a request after N written non-IDR frames in a row, under the keyframe_min_ms limit; an IDR restarts the count */
static void t_periodic_keyframe(void)
{
    fix *f = fx_new("periodic", 1);
    screen_dir d;
    size_t k1 = next_key(1);
    screen_dir_init(&d, KEY);
    f->cp.cfg.keyframe_frames = 5;
    CHECK(k1 >= 13 && k1 < H.n, "stream has a GOP of at least 13 frames (%zu)", k1);
    CHECK(cluster_producer_start(&f->cp) == CP_OK, "periodic: start");
    fx_config(f, &d);
    fx_send(f, &d, 0, 5);
    CHECK(f->kf_calls == 0, "periodic: IDR + 4 P frames, no request");
    fx_send(f, &d, 5, 6);
    CHECK(f->kf_calls == 1 && !strcmp(f->kf_why, "periodic"), "periodic: request after the 5th P frame");
    fx_send(f, &d, 6, 11);
    cluster_producer_tick(&f->cp);
    CHECK(f->kf_calls == 1 && f->cp.kf_pending, "periodic: 5 more P frames inside keyframe_min_ms: request held");
    f->vclock += 1000;
    cluster_producer_tick(&f->cp);
    CHECK(f->kf_calls == 2, "periodic: held request fires when the window ends (%d)", f->kf_calls);
    fx_send(f, &d, 11, 13);
    fx_send(f, &d, k1, k1 + 1);
    CHECK(f->cp.since_key == 0 && !f->cp.kf_pending, "periodic: the IDR restarts the count");
    f->cp.cfg.keyframe_frames = 0;
    f->vclock += 5000;
    fx_send(f, &d, k1 + 1, next_key(k1 + 1));
    CHECK(f->kf_calls == 2, "periodic off (0): no request in a whole GOP");
    fx_free(f);
}

static void owner_line(const char *dir, const char *src, unsigned long pid, uint32_t gen, const char *kind)
{
    char l[200];
    snprintf(l, sizeof l, "v=1 src=%s pid=%lu gen=%lu since_ms=%llu kind=%s", src, pid, (unsigned long)gen,
             (unsigned long long)pmcp_now_ms(), kind);
    pmcp_atomic_write(dir, "owner", l);
}

static void t_preempt(void)
{
    fix *f = fx_new("preempt", 0);
    screen_dir d;
    pmcp_owner ow, mine;
    pmcp_session se;
    uint64_t t0, dt = 0;
    uint32_t wseq;
    int r = CP_OK;
    size_t k1 = next_key(1);
    screen_dir_init(&d, KEY);
    CHECK(cluster_producer_start(&f->cp) == CP_OK, "start");
    pmcp_owner_read(f->dir, &mine);
    fx_config(f, &d);
    fx_send(f, &d, 0, 10);
    wseq = f->rd.m.ring->write_sequence;
    /* the cable arrives: owner src=wired with a live pid (our parent) */
    owner_line(f->dir, "wired", (unsigned long)getppid(), mine.gen + 1, "proxy");
    t0 = pmcp_now_ms();
    while (pmcp_now_ms() - t0 < 500) {                     /* the daemon's loop: tick at least every 10 ms */
        r = cluster_producer_tick(&f->cp);
        if (r == CP_E_PREEMPTED) { dt = pmcp_now_ms() - t0; break; }
        pmcp_sleep_ms(10);
    }
    CHECK(r == CP_E_PREEMPTED && dt <= PMCP_MOST_PREEMPT_MS, "preemption noticed in %llu ms (<= 100)", (unsigned long long)dt);
    CHECK(f->cp.state == CPS_PREEMPTED && f->cp.st.preemptions == 1, "state preempted");
    CHECK(pmcp_session_read(f->dir, "wireless", &se) == PMCP_OK && !se.start && !strcmp(se.reason, "preempted") && se.gen == mine.gen,
          "session stop reason=preempted with our gen");
    fx_send(f, &d, 10, 20);
    CHECK(f->rd.m.ring->write_sequence == wseq && f->cp.st.drop_not_owner == 10, "no ring write after preemption");
    /* frame path alone (no tick) also stops: a new fixture, preempted between two frames */
    cluster_producer_stop(&f->cp, "done");
    CHECK(pmcp_owner_read(f->dir, &ow) == PMCP_OK && !strcmp(ow.src, "wired"), "stop leaves the wired owner alone");
    CHECK(pmcp_session_read(f->dir, "wireless", &se) == PMCP_OK && !strcmp(se.reason, "preempted"), "no second stop line");
    /* retake: refused while wired lives, taken when the cable is gone */
    cluster_producer_new_stream(&f->cp);
    fx_config(f, &d);                                      /* the phone keeps streaming: config cached */
    CHECK(cluster_producer_start(&f->cp) == CP_E_BUSY, "retake refused while the wired owner lives");
    fx_send(f, &d, 20, 25);
    CHECK(f->rd.m.ring->write_sequence == wseq, "still nothing written");
    {
        char p[600];
        snprintf(p, sizeof p, "%s/owner", f->dir);
        unlink(p);                                         /* the wired supervisor released it */
    }
    wseq = f->rd.m.ring->write_sequence;
    CHECK(cluster_producer_start(&f->cp) == CP_OK, "retake when the owner is free");
    pmcp_owner_read(f->dir, &ow);
    CHECK(ow.gen == 1 && ow.pid == (unsigned long)getpid(), "new owner gen (file was removed: 1)");
    rd_drain(&f->rd);
    CHECK(f->rd.m.ring->write_sequence == wseq + 1 && f->rd.v[f->rd.n - 1].type == PMCP_RING_TYPE_CONFIG, "cached avcC published at retake");
    CHECK(f->kf_calls == 1 && !strcmp(f->kf_why, "start"), "keyframe requested at retake (%d %s)", f->kf_calls, f->kf_why);
    fx_send(f, &d, 25, k1 > 25 ? k1 : next_key(26));
    CHECK(f->rd.m.ring->write_sequence == wseq + 1, "P frames after retake dropped");
    fx_free(f);

    /* preemption seen on the frame path (no tick in between) */
    f = fx_new("preempt2", 0);
    screen_dir_init(&d, KEY);
    cluster_producer_start(&f->cp);
    pmcp_owner_read(f->dir, &mine);
    fx_config(f, &d);
    fx_send(f, &d, 0, 3);
    owner_line(f->dir, "aa", (unsigned long)getppid(), mine.gen + 1, "in");
    pmcp_sleep_ms(PMCP_OWNER_CHECK_MS + 2);
    wseq = f->rd.m.ring->write_sequence;
    fx_send(f, &d, 3, 4);
    CHECK(f->cp.state == CPS_PREEMPTED && f->rd.m.ring->write_sequence == wseq, "frame path: preempted, frame not written");
    fx_free(f);
}

static void t_busy_dead_noring(void)
{
    fix *f = fx_new("busy", 0);
    screen_dir d;
    pmcp_owner ow;
    pid_t child;
    screen_dir_init(&d, KEY);
    owner_line(f->dir, "aa", (unsigned long)getppid(), 7, "in");
    CHECK(cluster_producer_start(&f->cp) == CP_E_BUSY && f->cp.state == CPS_BUSY, "live aa owner: busy");
    fx_config(f, &d);
    fx_send(f, &d, 0, 5);
    CHECK(f->rd.m.ring->write_sequence == 0 && f->cp.st.drop_not_owner == 5, "busy: nothing written");
    CHECK(pmcp_owner_read(f->dir, &ow) == PMCP_OK && !strcmp(ow.src, "aa") && ow.gen == 7, "aa owner untouched");
    child = fork();
    if (child == 0) _exit(0);
    waitpid(child, NULL, 0);
    owner_line(f->dir, "wired", (unsigned long)child, 7, "proxy");   /* dead pid */
    CHECK(cluster_producer_start(&f->cp) == CP_OK, "dead owner taken over");
    CHECK(pmcp_owner_read(f->dir, &ow) == PMCP_OK && !strcmp(ow.src, "wireless") && ow.gen == 8, "gen = previous + 1");
    /* a stale wireless owner left by an earlier run of ours (dead pid): also taken */
    cluster_producer_stop(&f->cp, "done");
    owner_line(f->dir, "wireless", (unsigned long)child, 20, "in");
    CHECK(cluster_producer_start(&f->cp) == CP_OK, "own stale owner taken over");
    fx_free(f);

    {
        cluster_producer cp;
        cluster_producer_cfg c;
        char ring[600], dir[600];
        FILE *x;
        snprintf(ring, sizeof ring, "%s/no-ring.bin", TMP);
        snprintf(dir, sizeof dir, "%s/no-ring-src", TMP);
        memset(&c, 0, sizeof c);
        c.src_dir = dir; c.ring_path = ring; c.idr_path = ring;
        cluster_producer_init(&cp, &c);
        cluster_producer_new_stream(&cp);
        CHECK(cluster_producer_start(&cp) == CP_E_NORING && !exists(ring), "missing ring: not created by the producer");
        x = fopen(ring, "w");
        if (x) fclose(x);
        CHECK(cluster_producer_start(&cp) == CP_E_NORING, "uninitialised ring (no magic): waits");
        {
            char op[700];
            snprintf(op, sizeof op, "%s/owner", dir);
            CHECK(!exists(op), "no owner taken without a ring");
        }
        cluster_producer_stop(&cp, "done");
    }
}

static void t_config_checks(void)
{
    fix *f = fx_new("cfg", 1);
    uint8_t bad[8] = { 0, 66, 0, 30, 0xff, 0xe1, 0, 0 };
    static uint8_t huge[PMCP_CFG_CACHE_MAX + 8];
    uint8_t c2[1024];
    screen_dir d;
    size_t k1 = next_key(1);
    screen_dir_init(&d, KEY);
    cluster_producer_start(&f->cp);
    CHECK(cluster_producer_config(&f->cp, bad, sizeof bad) == CP_E_INVAL, "not an avcC: refused");
    memcpy(huge, H.avcc, H.avcc_len);
    CHECK(cluster_producer_config(&f->cp, huge, sizeof huge) == CP_E_INVAL, "avcC above the cache size: refused");
    CHECK(f->rd.m.ring->write_sequence == 0, "nothing written");
    fx_config(f, &d);
    fx_send(f, &d, 0, 5);
    /* a changed config (new SPS, e.g. another size): published, then wait for a keyframe */
    memcpy(c2, H.avcc, H.avcc_len);
    c2[3] ^= 1;
    CHECK(cluster_producer_config(&f->cp, c2, H.avcc_len) == CP_OK, "changed config written");
    CHECK(f->kf_calls == 1 && !strcmp(f->kf_why, "config") && f->log_hex == 2,
          "changed config: keyframe requested at once (visit 6), old and new avcC logged as hex (%d %s %d)", f->kf_calls, f->kf_why,
          f->log_hex);
    fx_send(f, &d, 5, k1);
    CHECK(f->cp.st.drop_wait_key == k1 - 5 && f->kf_calls == 1, "changed config: non-IDR dropped, one request");
    /* identical config again: no wait */
    fx_send(f, &d, k1, k1 + 2);
    CHECK(cluster_producer_config(&f->cp, c2, H.avcc_len) == CP_OK, "same config again");
    fx_send(f, &d, k1 + 2, k1 + 4);
    CHECK(f->cp.st.drop_wait_key == k1 - 5, "same config: no wait");
    {   /* only the first CLUSTER_CFG_HEX_LOGS changes of a connection are logged as hex */
        unsigned i;
        for (i = 0; i < 4; i++) {
            c2[3] ^= 2;
            cluster_producer_config(&f->cp, c2, H.avcc_len);
        }
        CHECK(f->log_hex == 2 * (int)CLUSTER_CFG_HEX_LOGS, "hex lines capped per connection (%d)", f->log_hex);
        fx_send(f, &d, k1 + 4, next_key(k1 + 4) + 1);
    }
    /* stream error (malformed record) -> wait + request */
    f->vclock += 2000;
    {
        int k0 = f->kf_calls;
        cluster_producer_stream_error(&f->cp, "stream-error");
        CHECK(f->kf_calls == k0 + 1 && f->cp.wait_key, "stream error requests a keyframe");
    }
    fx_free(f);
}

/* a refused (oversized) avcC through the producer: keyframe requested, nothing of the refused config's stream in the ring */
static void t_cfg_size_producer(void)
{
    fix *f = fx_new("cfgsize", 1);
    static uint8_t c1[CLUSTER_RX_CFG_MAX + 1];
    screen_dir d;
    size_t k1 = next_key(1), k2 = next_key(k1 + 1), n0;
    bytes s = { 0 };
    memcpy(c1, H.avcc, H.avcc_len);
    screen_dir_init(&d, KEY);
    CHECK(cluster_producer_start(&f->cp) == CP_OK, "start");
    fx_config(f, &d);
    fx_send(f, &d, 0, 3);
    n0 = f->rd.n;
    rec(&s, &d, SCREEN_OP_CONFIG, 0, c1, sizeof c1);
    cluster_rx_feed(&f->rx, s.b, s.n, fx_ev, f);
    free(s.b);
    CHECK(f->kf_calls == 1 && !strcmp(f->kf_why, "stream-error") && f->cp.wait_key, "refused avcC: keyframe requested (%d)", f->kf_calls);
    fx_send(f, &d, 3, k2 + 1);                            /* includes the IDR k1: still dropped, its avcC was refused */
    CHECK(f->rd.n == n0 && f->rx.st.drop_cfg == k2 + 1 - 3, "nothing written until a valid avcC (%zu slots, %llu dropped)",
          f->rd.n - n0, f->rx.st.drop_cfg);
    fx_config(f, &d);
    fx_send(f, &d, k2 + 1, k2 + 3);                       /* P frames after the valid avcC: still waiting for the IDR */
    CHECK(f->rd.n == n0 + 1 && f->rd.v[n0].type == PMCP_RING_TYPE_CONFIG, "the valid avcC is written, the P frames after it dropped");
    fx_send(f, &d, k1, k1 + 1);                           /* an IDR again (the test stream has only three) */
    CHECK(f->rd.n == n0 + 2 && f->rd.v[n0 + 1].type == PMCP_RING_TYPE_FRAME && (f->rd.v[n0 + 1].flags & 1),
          "then the IDR is written (%zu)", f->rd.n - n0);
    fx_free(f);
}

/* finding: the generation was read twice (ours, then the library's write path). Simulated window: our view is current, the
   library's view is behind (as when the bump falls between the two reads). A non-IDR frame must not go out behind an avcC. */
static void t_gen_mid_gop(void)
{
    fix *f = fx_new("genmid", 1);
    screen_dir d;
    size_t k1 = next_key(1), k2 = next_key(k1 + 1), n0;
    screen_dir_init(&d, KEY);
    CHECK(cluster_producer_start(&f->cp) == CP_OK, "start");
    fx_config(f, &d);
    fx_send(f, &d, 0, k1 + 2);
    n0 = f->rd.n;
    f->vclock += 5000;
    f->rd.m.ring->generation++;
    f->cp.gen_seen = f->rd.m.ring->generation;             /* our read already saw the new generation ... */
    CHECK(f->cp.lib.seen_ring_gen != f->cp.gen_seen && !f->cp.wait_key, "window set up");
    fx_send(f, &d, k1 + 2, k1 + 4);                        /* ... the library's would differ: P frames */
    CHECK(f->rd.n == n0, "no avcC + P frame (%zu slots written)", f->rd.n - n0);
    CHECK(f->kf_calls == 1 && !strcmp(f->kf_why, "ring-generation"), "keyframe requested (%d %s)", f->kf_calls, f->kf_why);
    fx_send(f, &d, k2, k2 + 1);
    CHECK(f->rd.n == n0 + 2 && f->rd.v[n0].type == PMCP_RING_TYPE_CONFIG && (f->rd.v[n0 + 1].flags & 1)
          && f->rd.v[n0 + 1].type == PMCP_RING_TYPE_FRAME, "avcC then the IDR");
    fx_free(f);

    /* the case the stress below hits only by timing: the bump falls between the avcC and the first frame. The avcC is sent
       again before the IDR (avcC, avcC, IDR), never a P frame behind it */
    f = fx_new("genearly", 1);
    screen_dir_init(&d, KEY);
    CHECK(cluster_producer_start(&f->cp) == CP_OK, "start");
    fx_config(f, &d);
    f->rd.m.ring->generation++;
    fx_send(f, &d, 0, 2);
    CHECK(f->rd.n == 4 && f->rd.v[0].type == PMCP_RING_TYPE_CONFIG && f->rd.v[1].type == PMCP_RING_TYPE_CONFIG
          && f->rd.v[2].type == PMCP_RING_TYPE_FRAME && (f->rd.v[2].flags & 1) && f->rd.v[3].type == PMCP_RING_TYPE_FRAME,
          "bump right after the avcC: avcC again, then the IDR (%zu slots)", f->rd.n);
    fx_free(f);

    /* stress: a second process bumps the generation all the time while frames flow; the first frame after every avcC slot
       must be a keyframe (never a non-IDR frame). An avcC directly followed by another avcC is correct and not counted: when
       the bump falls after an avcC went out (cluster_producer_config() or a start) but before the next frame, the frame path
       sees the new generation and must re-send the avcC (contract: the consumer that bumped drops what came before), so the
       ring holds avcC, avcC, IDR. That happens only when the child's first bump beats the first frame, which made the old
       check ("next slot must be an IDR") fail now and then with "1 of N". */
    {
        pid_t child;
        int bad = 0, cfgs = 0;
        f = fx_new("genstress", 1);
        screen_dir_init(&d, KEY);
        cluster_producer_start(&f->cp);
        fx_config(f, &d);
        child = fork();
        if (child == 0) {
            pmcp_ring_map m;
            uint64_t t0 = pmcp_now_ms();
            if (pmcp_ring_open(&m, f->ring, 0) != PMCP_OK) _exit(1);
            while (pmcp_now_ms() - t0 < 400) { m.ring->generation++; usleep(200); }
            _exit(0);
        }
        for (int rep = 0; rep < 4; rep++) {
            for (size_t i = 0; i < H.n; i++) {
                bytes s = { 0 };
                rec(&s, &d, SCREEN_OP_FRAME, ts_of(i), H.au[i], H.au_len[i]);
                cluster_rx_feed(&f->rx, s.b, s.n, fx_ev, f);
                free(s.b);
                f->vclock += 1100;                             /* every keyframe request fires */
                cluster_producer_tick(&f->cp);
                rd_drain(&f->rd);
                usleep(300);
            }
        }
        waitpid(child, NULL, 0);
        rd_drain(&f->rd);
        for (size_t i = 0; i < f->rd.n; i++) {
            if (f->rd.v[i].type != PMCP_RING_TYPE_CONFIG) continue;
            cfgs++;
            for (size_t j = i + 1; j < f->rd.n; j++) {
                if (f->rd.v[j].type == PMCP_RING_TYPE_CONFIG) continue;
                if (!(f->rd.v[j].type == PMCP_RING_TYPE_FRAME && (f->rd.v[j].flags & 1))) bad++;
                break;
            }
        }
        CHECK(bad == 0 && f->rd.overruns == 0, "generation stress: %d of %d avcC slots followed by a non-IDR frame", bad, cfgs);
        CHECK(f->cp.st.gen_changes > 0, "generation changes seen (%llu)", f->cp.st.gen_changes);
        fx_free(f);
    }
}

/* finding: the owner was held for the whole connection on keep-alives alone */
static void t_owner_idle(void)
{
    fix *f = fx_new("idle", 1);
    screen_dir d;
    pmcp_owner ow, mine;
    pmcp_session se;
    size_t k1 = next_key(1), k2 = next_key(k1 + 1), n0;
    screen_dir_init(&d, KEY);
    CHECK(cluster_producer_start(&f->cp) == CP_OK, "start");
    pmcp_owner_read(f->dir, &mine);
    fx_config(f, &d);
    fx_send(f, &d, 0, k1 + 2);
    n0 = f->rd.n;
    f->vclock += CLUSTER_OWNER_IDLE_MS - 1;
    cluster_producer_tick(&f->cp);
    CHECK(f->cp.state == CPS_ACTIVE && pmcp_owner_read(f->dir, &ow) == PMCP_OK, "4999 ms without frames: still the owner");
    f->vclock += 1;
    cluster_producer_tick(&f->cp);
    CHECK(f->cp.state == CPS_RELEASED && f->cp.st.idle_releases == 1, "owner idle without frames: released (%s)",
          cluster_producer_state_name(f->cp.state));
    CHECK(pmcp_owner_read(f->dir, &ow) == PMCP_E_NOENT, "owner file removed");
    CHECK(pmcp_session_read(f->dir, "wireless", &se) == PMCP_OK && !se.start && !strcmp(se.reason, "idle") && se.gen == mine.gen,
          "session stop reason=idle with our gen");
    f->vclock += 60000;
    cluster_producer_tick(&f->cp);
    CHECK(f->cp.state == CPS_RELEASED && pmcp_owner_read(f->dir, &ow) == PMCP_E_NOENT, "no retake without frames");
    fx_send(f, &d, k1 + 2, k1 + 4);                       /* P frames: retake, avcC re-sent, keyframe requested, P dropped */
    CHECK(f->cp.state == CPS_ACTIVE && f->cp.st.idle_retakes == 1 && pmcp_owner_read(f->dir, &ow) == PMCP_OK
          && !strcmp(ow.src, "wireless") && ow.pid == (unsigned long)getpid(), "next frame: owner retaken");
    CHECK(pmcp_session_read(f->dir, "wireless", &se) == PMCP_OK && se.start && se.gen == ow.gen, "session start again");
    CHECK(f->rd.n == n0 + 1 && f->rd.v[n0].type == PMCP_RING_TYPE_CONFIG && f->rd.v[n0].size == H.avcc_len, "cached avcC re-sent only");
    CHECK(f->kf_calls == 1 && !strcmp(f->kf_why, "idle-retake"), "keyframe requested (%d %s)", f->kf_calls, f->kf_why);
    fx_send(f, &d, k2, k2 + 2);
    CHECK(f->rd.n == n0 + 3 && (f->rd.v[n0 + 1].flags & 1) && !(f->rd.v[n0 + 2].flags & 1), "IDR, then P frames pass");
    /* keep-alives are not frames */
    {
        bytes s = { 0 };
        for (int i = 0; i < (int)(CLUSTER_OWNER_IDLE_MS / 1000u) + 1; i++) {
            rec(&s, &d, SCREEN_OP_KEEPALIVE, 0, NULL, 0);
            cluster_rx_feed(&f->rx, s.b, s.n, fx_ev, f);
            s.n = 0;
            f->vclock += 1000;
            cluster_producer_tick(&f->cp);
        }
        free(s.b);
    }
    CHECK(f->cp.state == CPS_RELEASED && f->cp.st.idle_releases == 2, "keep-alives alone: released again");
    /* an idle release never removes an owner that is not ours (the check right before may be throttled) */
    fx_send(f, &d, k1, k1 + 1);                           /* retake with an IDR: written at once */
    CHECK(f->cp.state == CPS_ACTIVE && f->cp.st.idle_retakes == 2 && f->kf_calls == 1, "retaken by an IDR, no request (%d)", f->kf_calls);
    owner_line(f->dir, "aa", (unsigned long)getppid(), 99, "in");
    f->vclock += CLUSTER_OWNER_IDLE_MS;
    cluster_producer_tick(&f->cp);
    CHECK(f->cp.state != CPS_ACTIVE && pmcp_owner_read(f->dir, &ow) == PMCP_OK && !strcmp(ow.src, "aa") && ow.gen == 99,
          "foreign owner left alone (%s)", cluster_producer_state_name(f->cp.state));
    fx_free(f);

    /* busy without frames: no more retakes until frames come (the caller retakes only BUSY/PREEMPTED) */
    f = fx_new("idlebusy", 1);
    screen_dir_init(&d, KEY);
    owner_line(f->dir, "aa", (unsigned long)getppid(), 7, "in");
    CHECK(cluster_producer_start(&f->cp) == CP_E_BUSY, "busy");
    f->vclock += CLUSTER_OWNER_IDLE_MS;
    cluster_producer_tick(&f->cp);
    CHECK(f->cp.state == CPS_RELEASED, "busy and idle: released state (%s)", cluster_producer_state_name(f->cp.state));
    fx_config(f, &d);
    fx_send(f, &d, 0, 1);
    CHECK(f->cp.state == CPS_BUSY && f->cp.st.drop_not_owner == 1, "a frame tries the retake, still busy: dropped");
    {
        char p[600];
        snprintf(p, sizeof p, "%s/owner", f->dir);
        unlink(p);
    }
    CHECK(cluster_producer_start(&f->cp) == CP_OK, "caller's retake works once the owner is free");
    fx_free(f);
}

int main(int argc, char **argv)
{
    char err[128];
    if (argc != 3) { fprintf(stderr, "usage: test_cluster <temp dir> <file.h264>\n"); return 2; }
    TMP = argv[1];
    if (h264_load(argv[2], &H, err, sizeof err) != 0) { printf("FAIL: %s\n", err); return 1; }
    printf("stream: %zu access units, avcC %zu bytes\n", H.n, H.avcc_len);
    t_rx_basic();
    t_rx_badtag();
    t_rx_sizes();
    t_rx_opcode();
    t_rx_cfg_size();
    t_e2e();
    t_before_config_and_wait_key();
    t_generation();
    t_idr_file();
    t_preempt();
    t_busy_dead_noring();
    t_config_checks();
    t_cfg_size_producer();
    t_gen_mid_gop();
    t_owner_idle();
    t_periodic_keyframe();
    h264_free(&H);
    printf("%d checks, %d failed\n", n_ok + n_fail, n_fail);
    return n_fail ? 1 : 0;
}
