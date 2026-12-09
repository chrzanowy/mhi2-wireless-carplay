/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host tests of the audio relay. Driven by run_tests.sh, which makes the reference streams with ffmpeg first.
     test_audio all <dir>          in-process tests over loopback UDP with a virtual clock (deterministic)
     test_audio cmp <ref.wav> <out.wav> <min_snr_db> <max_len_diff_frames> [maxlag]
   Files expected in <dir>: media.aac (ADTS, AAC-LC 48 kHz stereo) + media_ref.wav (its ffmpeg decode), s16.ogg / s48.ogg (Opus
   mono 16 / 48 kHz, 20 ms) + s16_ref.wav / s48_ref.wav, mic_in.wav (16 kHz mono). Writes out_*.wav and mic_out.ogg there. */
#include "audio.h"
#include "codec.h"
#include "jitter.h"
#include "mic.h"
#include "relay.h"
#include "rtp.h"
#include "sink.h"
#include "testlib.h"
#include "wav.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static const uint8_t KEY[32] = { 0x10, 0x32, 0x54, 0x76, 0x98, 0xba, 0xdc, 0xfe, 1, 2, 3, 4, 5, 6, 7, 8,
                                 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24 };
static const uint8_t WKEY[32] = { 0xa5, 0x5a, 0xc3, 0x3c, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x77 };
static const char *dir;
static char path_buf[4][1024];
static int path_i;
/* path in the test directory; four rotating buffers, so two or three P() can be passed to one call */
static const char *P(const char *name)
{
    char *b = path_buf[path_i++ & 3];
    snprintf(b, sizeof path_buf[0], "%s/%s", dir, name);
    return b;
}

/* ---------------------------------------------------------------- virtual-clock stream driver */
enum { EV_NORMAL = 0, EV_DROP = 1 };
struct ev { size_t idx; int64_t at; int wrongkey; };

struct run {
    relay *r;
    int rx;                    /* the relay's socket */
    unsigned port;
    int tx;                    /* the phone's socket */
    int64_t now;
    int sink_rx;               /* optional: a socket receiving sink_pcm_udp packets, drained after every tick */
    audio_sink *sink_udp;      /* the sink_pcm_udp whose packets sink_rx receives */
    uint64_t sink_got;
    void (*on_sink_pkt)(const uint8_t *d, long n, int64_t now);
};

static void run_until(struct run *x, int64_t t)
{
    for (;;) {
        int64_t d = relay_next_due(x->r);
        if (d > t) break;
        if (d > x->now) x->now = d;
        relay_tick(x->r, x->now);
        if (x->sink_rx >= 0) {
            /* loopback delivery is not synchronous: wait for exactly as many packets as the sink has sent */
            uint8_t b[2048];
            long n;
            while (x->sink_got < sink_pcm_udp_stats(x->sink_udp)->packets && (n = udp_recv_wait(x->sink_rx, b, sizeof b, 2000)) > 0) {
                x->on_sink_pkt(b, n, x->now);
                x->sink_got++;
            }
        }
    }
    if (t > x->now) x->now = t;
}

static void deliver(struct run *x, const uint8_t *d, size_t n)
{
    uint8_t b[RELAY_MAX_DGRAM + 1];
    long k;
    CHECK(udp_send_loopback(x->tx, x->port, d, n) == 0, "loopback send");
    k = udp_recv_wait(x->rx, b, sizeof b, 2000);
    CHECK(k == (long)(n > sizeof b ? sizeof b : n), "loopback receive %ld of %zu", k, n);
    if (k > 0) relay_input(x->r, b, (size_t)k, x->now);
}

/* events sorted by time; each sends packet idx of p (RTP seq = seq0 + idx, ts = idx * step) */
static void run_events(struct run *x, const struct pkts *p, const struct ev *ev, size_t nev, unsigned pt, unsigned step)
{
    uint8_t d[RELAY_MAX_DGRAM];
    for (size_t e = 0; e < nev; e++) {
        size_t i = ev[e].idx;
        int n;
        run_until(x, ev[e].at);
        n = phone_seal(ev[e].wrongkey ? WKEY : KEY, pt, (uint16_t)(65000u + i), (uint32_t)(0xfffff000u + i * step), 0x5eed,
                       p->buf + p->off[i], p->len[i], 1000u + i, d, sizeof d);   /* counter and seq rise together */
        CHECK(n > 0, "seal");
        deliver(x, d, (size_t)n);
    }
    run_until(x, x->now + 10 * 1000000);   /* drain: everything due within 10 s */
}

static int64_t frame_us(unsigned step, unsigned clock) { return (int64_t)step * 1000000 / clock; }

static struct ev *plain_events(const struct pkts *p, int64_t dt, size_t *nev)
{
    struct ev *ev = calloc(p->n, sizeof *ev);
    for (size_t i = 0; i < p->n; i++) { ev[i].idx = i; ev[i].at = 1000000 + (int64_t)i * dt; }
    *nev = p->n;
    return ev;
}

static int open_run(struct run *x, const struct relay_cfg *c, audio_sink *s)
{
    char err[128] = "";
    memset(x, 0, sizeof *x);
    x->sink_rx = -1;
    x->rx = udp_open_loopback(&x->port);
    { unsigned p0 = 0; x->tx = udp_open_loopback(&p0); }
    x->r = relay_open(c, s, err, sizeof err);
    CHECK(x->r != NULL, "relay_open: %s", err);
    x->now = 0;
    return x->r ? 0 : -1;
}

static void close_run(struct run *x)
{
    relay_close(x->r);
    close(x->rx);
    close(x->tx);
}

static int compare_files(const char *ref, const char *out, double min_snr, long max_len_diff, long maxlag, struct cmp_result *cr)
{
    int16_t *a = NULL, *b = NULL;
    size_t fa, fb;
    unsigned ra, ca, rb, cb;
    int r = -1;
    memset(cr, 0, sizeof *cr);
    if (wav_read_all(ref, &a, &fa, &ra, &ca) != 0 || wav_read_all(out, &b, &fb, &rb, &cb) != 0) {
        printf("cannot read %s or %s\n", ref, out); free(a); free(b); return -1;
    }
    if (ra != rb || ca != cb) printf("format differs: %u/%u vs %u/%u\n", ra, ca, rb, cb);
    else if (pcm_compare(a, fa, b, fb, ca, maxlag, 2048, cr) == 0) {
        long d = (long)fa - (long)fb;
        printf("  %s: %zu frames vs ref %zu (diff %ld), lag %ld, SNR %.1f dB\n", out, fb, fa, d, cr->lag, cr->snr_db);
        r = cr->snr_db >= min_snr && labs(d) <= max_len_diff ? 0 : -1;
    }
    free(a); free(b);
    return r;
}

static int files_equal(const char *a, const char *b)
{
    FILE *f = fopen(a, "rb"), *g = fopen(b, "rb");
    int r = f && g ? 0 : -1, c1, c2;
    while (r == 0) {
        c1 = fgetc(f); c2 = fgetc(g);
        if (c1 != c2) r = -1;
        if (c1 == EOF) break;
    }
    if (f) fclose(f);
    if (g) fclose(g);
    return r;
}

static struct relay_cfg aac_cfg(void)
{
    struct relay_cfg c;
    memset(&c, 0, sizeof c);
    memcpy(c.key, KEY, 32);
    c.stream_type = 102; c.codec = AUDIO_CODEC_AAC_LC; c.rate = 48000; c.channels = 2; c.adaptive = -1;
    c.asc[0] = 0x11; c.asc[1] = 0x90; c.asc_len = 2;
    return c;
}

static struct relay_cfg opus_cfg(unsigned rate)
{
    struct relay_cfg c;
    memset(&c, 0, sizeof c);
    memcpy(c.key, KEY, 32);
    c.stream_type = 100; c.codec = AUDIO_CODEC_OPUS; c.rate = rate; c.channels = 1; c.adaptive = -1;
    return c;
}

/* One stream through the relay into a WAV sink; returns the stats copy. */
static struct relay_stats stream_to_wav(const struct relay_cfg *c, const struct pkts *p, const struct ev *ev, size_t nev,
                                        unsigned pt, unsigned step, const char *out)
{
    struct run x;
    struct relay_stats st;
    audio_sink *s = sink_wav_open(out);
    memset(&st, 0, sizeof st);
    unlink(out);
    if (open_run(&x, c, s) == 0) {
        run_events(&x, p, ev, nev, pt, step);
        st = *relay_get_stats(x.r);
        close_run(&x);
    }
    sink_close(s);
    return st;
}

/* ---------------------------------------------------------------- tests */
static struct pkts aac, o16, o48;
static uint64_t aac_clean_frames;

static void t_media_clean(void)
{
    size_t nev;
    struct ev *ev = plain_events(&aac, frame_us(1024, 48000), &nev);
    struct relay_cfg c = aac_cfg();
    struct cmp_result cr;
    struct relay_stats st = stream_to_wav(&c, &aac, ev, nev, 96, 1024, P("out_media.wav"));
    printf("media AAC-LC: %zu packets, frames_out %llu\n", aac.n, (unsigned long long)st.frames_out);
    CHECK(st.packets == aac.n && st.decrypt_fail == 0 && st.malformed == 0 && st.lost == 0 && st.concealed == 0 && st.decode_errors == 0,
          "media clean stats: pk %llu fail %llu mal %llu lost %llu conc %llu decerr %llu", (unsigned long long)st.packets,
          (unsigned long long)st.decrypt_fail, (unsigned long long)st.malformed, (unsigned long long)st.lost,
          (unsigned long long)st.concealed, (unsigned long long)st.decode_errors);
    CHECK(compare_files(P("media_ref.wav"), P("out_media.wav"), 30.0, 1024, 2048, &cr) == 0, "media vs ffmpeg decode");
    aac_clean_frames = st.frames_out;
    free(ev);
}

/* Opus stream at rate, decoded at out_rate (ffmpeg's reference decode is always at 48 kHz: comparing at 48 kHz avoids a resampler
   in the comparison) */
static void t_opus_clean(const struct pkts *p, unsigned rate, unsigned out_rate, const char *ref, const char *out, double min_snr)
{
    size_t nev;
    unsigned step = rate / 50, ostep = out_rate / 50;
    struct ev *ev = plain_events(p, 20000, &nev);
    struct relay_cfg c = opus_cfg(rate);
    c.out_rate = out_rate;
    struct cmp_result cr;
    struct relay_stats st = stream_to_wav(&c, p, ev, nev, 100, step, P(out));
    printf("opus %u Hz: %zu packets, frames_out %llu\n", rate, p->n, (unsigned long long)st.frames_out);
    CHECK(st.packets == p->n && st.decrypt_fail == 0 && st.lost == 0 && st.concealed == 0 && st.decode_errors == 0
          && st.frames_out == (uint64_t)p->n * ostep, "opus %u clean stats", rate);
    CHECK(compare_files(P(ref), P(out), min_snr, ostep, 2 * ostep, &cr) == 0, "opus %u vs ffmpeg decode", rate);
    free(ev);
}

static void t_media_loss_reorder_dup(void)
{
    size_t nev, i;
    int64_t dt = frame_us(1024, 48000);
    struct ev *ev = plain_events(&aac, dt, &nev), *e2;
    struct relay_cfg c = aac_cfg();
    struct relay_stats st;
    struct cmp_result cr;
    /* loss: packets 50, 51 and 120 never arrive */
    e2 = calloc(nev, sizeof *e2);
    size_t k = 0;
    for (i = 0; i < nev; i++) if (i != 50 && i != 51 && i != 120) e2[k++] = ev[i];
    st = stream_to_wav(&c, &aac, e2, k, 96, 1024, P("out_media_loss.wav"));
    CHECK(st.lost == 3 && st.concealed == 3, "loss: lost %llu concealed %llu (want 3/3)", (unsigned long long)st.lost, (unsigned long long)st.concealed);
    CHECK(st.frames_out == aac_clean_frames, "loss: output length preserved (%llu vs %llu)", (unsigned long long)st.frames_out,
          (unsigned long long)aac_clean_frames);
    CHECK(compare_files(P("media_ref.wav"), P("out_media_loss.wav"), 8.0, 1024, 2048, &cr) == 0, "loss output still close to ref");
    free(e2);

    /* reorder: (60,61) and (150,151) swapped in arrival order -> output identical to the clean run */
    e2 = calloc(nev, sizeof *e2);
    memcpy(e2, ev, nev * sizeof *e2);
    e2[60].idx = 61; e2[61].idx = 60; e2[150].idx = 151; e2[151].idx = 150;
    st = stream_to_wav(&c, &aac, e2, nev, 96, 1024, P("out_media_reorder.wav"));
    CHECK(st.reordered == 2 && st.lost == 0 && st.concealed == 0, "reorder: reordered %llu lost %llu", (unsigned long long)st.reordered,
          (unsigned long long)st.lost);
    CHECK(files_equal(P("out_media.wav"), P("out_media_reorder.wav")) == 0, "reorder: output identical to the clean run");
    free(e2);

    /* duplicates: 30 twice back to back, 90 twice, 10 again 30 packets later (already played) */
    e2 = calloc(nev + 3, sizeof *e2);
    k = 0;
    for (i = 0; i < nev; i++) {
        e2[k++] = ev[i];
        if (i == 30 || i == 90) e2[k++] = ev[i];
        if (i == 40) { e2[k] = ev[i]; e2[k].idx = 10; k++; }
    }
    st = stream_to_wav(&c, &aac, e2, k, 96, 1024, P("out_media_dup.wav"));
    /* a re-sent packet carries the same counter: the anti-replay window drops it before the jitter buffer sees it */
    CHECK(st.replayed == 3 && st.duplicates == 0 && st.lost == 0 && st.concealed == 0 && st.frames_out == aac_clean_frames,
          "dup: replayed %llu duplicates %llu lost %llu frames %llu", (unsigned long long)st.replayed,
          (unsigned long long)st.duplicates, (unsigned long long)st.lost, (unsigned long long)st.frames_out);
    {
        int same = files_equal(P("out_media.wav"), P("out_media_dup.wav"));
        CHECK(same == 0, "dup: output identical to the clean run");
    }
    free(e2);

    /* a late packet: 70 arrives 1.5 s after its time (latency 1 s): concealed, counted late, length kept */
    e2 = calloc(nev, sizeof *e2);
    memcpy(e2, ev, nev * sizeof *e2);
    {
        struct ev late = e2[70];
        late.at += 1500000;
        memmove(e2 + 70, e2 + 71, (nev - 71) * sizeof *e2);
        for (i = 70; i < nev - 1 && e2[i].at < late.at; i++) {}
        memmove(e2 + i + 1, e2 + i, (nev - 1 - i) * sizeof *e2);
        e2[i] = late;
    }
    st = stream_to_wav(&c, &aac, e2, nev, 96, 1024, P("out_media_late.wav"));
    CHECK(st.late == 1 && st.lost == 1 && st.concealed == 1 && st.frames_out == aac_clean_frames,
          "late: late %llu lost %llu concealed %llu", (unsigned long long)st.late, (unsigned long long)st.lost,
          (unsigned long long)st.concealed);
    free(e2);
    free(ev);
}

static void t_opus_loss_adaptive(void)
{
    size_t nev, i, k = 0;
    struct ev *ev = plain_events(&o16, 20000, &nev), *e2 = calloc(nev, sizeof *e2);
    struct relay_cfg c = opus_cfg(16000);
    struct relay_stats st;
    for (i = 0; i < nev; i++) if (i % 37 != 5) e2[k++] = ev[i];
    st = stream_to_wav(&c, &o16, e2, k, 100, 320, P("out_s16_loss.wav"));
    CHECK(st.lost == nev - k && st.concealed == nev - k && st.frames_out == (uint64_t)nev * 320,
          "opus loss: lost %llu concealed %llu (want %zu), frames %llu (want %zu)", (unsigned long long)st.lost,
          (unsigned long long)st.concealed, nev - k, (unsigned long long)st.frames_out, nev * 320);
    free(e2);

    /* adaptive: every 25th packet 100 ms late (start target 60 ms): late ones concealed, target grows, then quiet */
    e2 = calloc(nev, sizeof *e2);
    memcpy(e2, ev, nev * sizeof *e2);
    for (i = 0; i < nev; i++) if (i % 25 == 10 && i < 100) e2[i].at += 100000;
    /* keep arrival order sorted by time */
    for (i = 1; i < nev; i++) { struct ev t = e2[i]; size_t j = i; while (j > 0 && e2[j - 1].at > t.at) { e2[j] = e2[j - 1]; j--; } e2[j] = t; }
    {
        struct run x;
        audio_sink *s = sink_wav_open(P("out_s16_adapt.wav"));
        if (open_run(&x, &c, s) == 0) {
            unsigned lat0 = relay_latency_ms(x.r), lat1;
            run_events(&x, &o16, e2, nev, 100, 320);
            lat1 = relay_latency_ms(x.r);
            st = *relay_get_stats(x.r);
            printf("opus adaptive: latency %u -> %u ms, late %llu, lost %llu, concealed %llu\n", lat0, lat1,
                   (unsigned long long)st.late, (unsigned long long)st.lost, (unsigned long long)st.concealed);
            CHECK(st.late >= 1 && lat1 > lat0, "adaptive: late %llu, latency %u -> %u", (unsigned long long)st.late, lat0, lat1);
            CHECK(st.lost == st.late, "adaptive: every late packet was concealed as lost");
            CHECK(st.frames_out >= (uint64_t)nev * 320 && st.frames_out <= (uint64_t)(nev + 20) * 320, "adaptive: frames %llu",
                  (unsigned long long)st.frames_out);
            close_run(&x);
        }
        sink_close(s);
    }
    free(e2);
    free(ev);
}

static void t_wrong_key(void)
{
    size_t nev;
    struct ev *ev = plain_events(&aac, frame_us(1024, 48000), &nev);
    struct relay_cfg c = aac_cfg();
    struct relay_stats st;
    struct stat sb;
    for (size_t i = 0; i < nev; i++) ev[i].wrongkey = 1;
    st = stream_to_wav(&c, &aac, ev, nev, 96, 1024, P("out_wrongkey.wav"));
    CHECK(st.decrypt_fail == nev && st.frames_out == 0 && st.concealed == 0, "wrong key: fail %llu frames %llu",
          (unsigned long long)st.decrypt_fail, (unsigned long long)st.frames_out);
    CHECK(stat(P("out_wrongkey.wav"), &sb) != 0, "wrong key: no output file");
    free(ev);
}

static uint32_t rng = 12345;
static uint32_t rnd(void) { rng = rng * 1103515245u + 12345u; return rng >> 8; }

static void t_fuzz(void)
{
    struct relay_cfg ca = aac_cfg(), co = opus_cfg(48000);
    audio_sink *s1 = sink_wav_open(P("out_fuzz_aac.wav")), *s2 = sink_wav_open(P("out_fuzz_opus.wav"));
    char err[128];
    relay *ra = relay_open(&ca, s1, err, sizeof err), *ro = relay_open(&co, s2, err, sizeof err);
    uint8_t d[70000], pl[1600];
    uint64_t want_mal = 0, want_fail = 0;
    int64_t now = 0;
    struct run x;
    CHECK(ra && ro, "fuzz: relays");
    if (!ra || !ro) return;
    /* in-process: short, huge, garbage, wrong version/CSRC/extension */
    for (int i = 0; i < 20000; i++) {
        size_t n;
        int kind = (int)(rnd() % 6);
        if (kind == 0) n = rnd() % (AUDIO_RTP_HDR + AUDIO_TAIL + 1);                     /* too short */
        else if (kind == 1) n = RELAY_MAX_DGRAM + 1 + rnd() % 60000;                       /* too long */
        else n = AUDIO_RTP_HDR + AUDIO_TAIL + 1 + rnd() % 1500;
        for (size_t k = 0; k < n; k++) d[k] = (uint8_t)rnd();
        if (kind >= 2) d[0] = 0x80;
        if (kind == 2) d[0] = 0x40;                                                       /* version 1 */
        if (kind == 3) d[0] = 0x81;                                                       /* one CSRC */
        if (kind == 4) d[0] = 0x90;                                                       /* extension */
        if (kind <= 4) want_mal++; else want_fail++;
        relay_input(ra, d, n, now); relay_input(ro, d, n, now);
        now += 1000;
        if (i % 50 == 0) { relay_tick(ra, now); relay_tick(ro, now); }
    }
    CHECK(relay_get_stats(ra)->malformed == want_mal && relay_get_stats(ra)->decrypt_fail == want_fail && relay_get_stats(ra)->frames_out == 0,
          "fuzz: malformed %llu/%llu fail %llu/%llu", (unsigned long long)relay_get_stats(ra)->malformed, (unsigned long long)want_mal,
          (unsigned long long)relay_get_stats(ra)->decrypt_fail, (unsigned long long)want_fail);
    /* correctly sealed garbage payloads: the decoders must refuse or survive them; every packet still gives one frame */
    for (int i = 0; i < 3000; i++) {
        size_t n = 1 + rnd() % 1400;
        int k;
        for (size_t j = 0; j < n; j++) pl[j] = (uint8_t)rnd();
        k = phone_seal(KEY, 96, (uint16_t)i, (uint32_t)i * 1024u, 1, pl, n, (uint64_t)i, d, sizeof d);
        relay_input(ra, d, (size_t)k, now);
        k = phone_seal(KEY, 100, (uint16_t)i, (uint32_t)i * 960u, 1, pl, n, (uint64_t)i, d, sizeof d);
        relay_input(ro, d, (size_t)k, now);
        now += 21334;
        relay_tick(ra, now); relay_tick(ro, now);
    }
    relay_tick(ra, now + 5000000); relay_tick(ro, now + 5000000);
    printf("fuzz: aac decode_errors %llu frames %llu; opus decode_errors %llu frames %llu\n",
           (unsigned long long)relay_get_stats(ra)->decode_errors, (unsigned long long)relay_get_stats(ra)->frames_out,
           (unsigned long long)relay_get_stats(ro)->decode_errors, (unsigned long long)relay_get_stats(ro)->frames_out);
    CHECK(relay_get_stats(ra)->decode_errors > 0 && relay_get_stats(ro)->decode_errors > 0, "fuzz: decoders refused garbage");
    relay_close(ra); relay_close(ro);
    sink_close(s1); sink_close(s2);

    /* oversized and empty datagrams through loopback UDP */
    {
        audio_sink *s = sink_wav_open(P("out_fuzz_udp.wav"));
        struct relay_cfg c = aac_cfg();
        if (open_run(&x, &c, s) == 0) {
            memset(d, 0x80, sizeof d);
            deliver(&x, d, 9000);
            deliver(&x, d, 1);
            deliver(&x, d, 35);
            CHECK(relay_get_stats(x.r)->malformed == 3, "udp fuzz: malformed %llu", (unsigned long long)relay_get_stats(x.r)->malformed);
            close_run(&x);
        }
        sink_close(s);
    }
}

/* sink_pcm_udp: sizes, big-endian samples, RTP sequence/timestamps, pacing */
static struct {
    int n, bad_size, bad_seq, bad_ts, bad_be, bad_marker, bad_pt;
    double max_dev_us, last_dev_us;
    long total_samples;
    uint16_t seq; uint32_t ts;
    int64_t t_first;
    long sample_idx;
    unsigned ch, fpp, rate;
    int check_ramp;
} sk;

static int16_t ramp(long i) { return (int16_t)((i * 37) & 0xffff); }

static void on_sink(const uint8_t *d, long n, int64_t now)
{
    if (n > SINK_UDP_MAX_DGRAM || n != (long)(12 + sk.fpp * sk.ch * 2)) sk.bad_size++;
    if (rtp_version(d) != 2 || rtp_pt(d) != 100) sk.bad_pt++;
    if (sk.n == 0) { sk.t_first = now; if (!(d[1] & 0x80)) sk.bad_marker++; }
    else {
        if (rtp_seq(d) != (uint16_t)(sk.seq + 1)) sk.bad_seq++;
        if (rtp_ts(d) != sk.ts + sk.fpp) sk.bad_ts++;
        if (d[1] & 0x80) sk.bad_marker++;
        double expect = (double)sk.n * sk.fpp * 1e6 / sk.rate, got = (double)(now - sk.t_first), dev = got > expect ? got - expect : expect - got;
        if (sk.last_dev_us > sk.max_dev_us) sk.max_dev_us = sk.last_dev_us;   /* the newest one is checked when the next arrives */
        sk.last_dev_us = dev;
    }
    if (sk.check_ramp)
        for (long i = 12; i + 1 < n && sk.sample_idx < sk.total_samples; i += 2, sk.sample_idx++) {
            int16_t v = (int16_t)((uint16_t)d[i] << 8 | d[i + 1]);
            if (v != ramp(sk.sample_idx)) { sk.bad_be++; break; }
        }
    sk.seq = rtp_seq(d); sk.ts = rtp_ts(d);
    sk.n++;
}

/* receive exactly the packets the sink has sent so far (loopback delivery is not synchronous) */
static void drain_sink(int rx, audio_sink *s, int64_t now)
{
    uint8_t d[2048];
    long n;
    while ((uint64_t)sk.n < sink_pcm_udp_stats(s)->packets && (n = udp_recv_wait(rx, d, sizeof d, 2000)) > 0) on_sink(d, n, now);
}

static void t_sink_udp(void)
{
    unsigned port = 0;
    int rx = udp_open_loopback(&port);
    struct sink_pcm_udp_cfg c;
    char err[128];
    audio_sink *s;
    int16_t pcm[1024 * 2];
    long idx = 0;
    int64_t t0 = 5000000, now = t0;
    memset(&c, 0, sizeof c);
    c.host = "127.0.0.1"; c.port = port; c.rate = 48000; c.channels = 2; c.frames_per_packet = 352; c.payload_type = 100;
    c.ssrc = 7; c.seq0 = 65530; c.ts0 = 0xfffffe00u;
    s = sink_pcm_udp_open(&c, err, sizeof err);
    CHECK(s != NULL, "sink_pcm_udp_open: %s", err);
    if (!s) return;
    memset(&sk, 0, sizeof sk);
    sk.ch = 2; sk.fpp = 352; sk.rate = 48000; sk.check_ramp = 1; sk.total_samples = 141L * 1024 * 2;
    /* 3 s of 1024-frame blocks, each handed over at its due time; ticks every 1 ms */
    for (int b = 0; b < 141; b++) {
        int64_t due = t0 + (int64_t)b * 1024 * 1000000 / 48000;
        while (now < due) {
            sink_tick(s, now);
            drain_sink(rx, s, now);
            now += 1000;
        }
        for (int i = 0; i < 1024 * 2; i++) pcm[i] = ramp(idx++);
        CHECK(sink_write(s, pcm, 1024, 48000, 2, due) == 0, "sink write");
    }
    for (int k = 0; k < 200; k++) {
        sink_tick(s, now);
        drain_sink(rx, s, now);
        now += 1000;
    }
    printf("sink_pcm_udp: %d packets, max pacing deviation %.0f us, padded %llu\n", sk.n, sk.max_dev_us,
           (unsigned long long)sink_pcm_udp_stats(s)->padded);
    CHECK(sk.n == (141 * 1024 + 351) / 352, "sink: %d packets", sk.n);
    CHECK(!sk.bad_size && !sk.bad_seq && !sk.bad_ts && !sk.bad_be && !sk.bad_marker && !sk.bad_pt,
          "sink: size %d seq %d ts %d be %d marker %d pt %d", sk.bad_size, sk.bad_seq, sk.bad_ts, sk.bad_be, sk.bad_marker, sk.bad_pt);
    CHECK(sk.max_dev_us <= 1500, "sink pacing deviation %.0f us", sk.max_dev_us);
    sink_close(s);

    /* conversion: Opus 16 kHz mono through the relay into a 48 kHz stereo receiver, 1416-byte packets at most */
    {
        struct run x;
        size_t nev;
        struct ev *ev = plain_events(&o16, 20000, &nev);
        struct relay_cfg rc = opus_cfg(16000);
        port = 0;
        close(rx);
        rx = udp_open_loopback(&port);
        c.port = port; c.frames_per_packet = 0; c.seq0 = 0; c.ts0 = 0;
        s = sink_pcm_udp_open(&c, err, sizeof err);
        memset(&sk, 0, sizeof sk);
        sk.ch = 2; sk.fpp = 352; sk.rate = 48000;
        if (s && open_run(&x, &rc, s) == 0) {
            x.sink_rx = rx; x.sink_udp = s; x.on_sink_pkt = on_sink;
            run_events(&x, &o16, ev, nev, 100, 320);
            printf("sink_pcm_udp from Opus 16k: %d packets for %zu input packets\n", sk.n, nev);
            CHECK(sk.n >= (int)(nev * 960 / 352) && sk.n <= (int)(nev * 960 / 352) + 2 && !sk.bad_size && !sk.bad_seq && !sk.bad_ts,
                  "sink conversion: %d packets, size %d seq %d ts %d", sk.n, sk.bad_size, sk.bad_seq, sk.bad_ts);
            CHECK(sk.max_dev_us <= 1500, "sink conversion pacing %.0f us", sk.max_dev_us);
            close_run(&x);
        }
        sink_close(s);
        free(ev);
    }
    close(rx);
}

/* microphone: WAV -> Opus -> sealed datagrams; the "phone" opens them with the same key and writes an Ogg file for ffmpeg */
struct mic_rx { int fd; unsigned port; };
static int mic_emit(void *ctx, const uint8_t *pkt, size_t n)
{
    struct mic_rx *m = ctx;
    return udp_send_loopback(m->fd, m->port, pkt, n);
}

static void t_mic(void)
{
    int16_t *pcm;
    size_t frames, sent_frames = 0;
    unsigned rate, ch, port = 0, p0 = 0;
    struct mic_cfg c;
    struct mic_rx tx;
    char err[128];
    mic *m;
    struct pkts got;
    int rx = udp_open_loopback(&port), bad = 0, n = 0;
    uint16_t seq = 0;
    uint32_t ts = 0;
    uint64_t ctr = 0;
    memset(&got, 0, sizeof got);
    tx.fd = udp_open_loopback(&p0); tx.port = port;
    CHECK(wav_read_all(P("mic_in.wav"), &pcm, &frames, &rate, &ch) == 0 && rate == 16000 && ch == 1, "mic_in.wav");
    memset(&c, 0, sizeof c);
    memcpy(c.key, WKEY, 32);
    c.rate = 16000; c.channels = 1; c.ssrc = 99; c.seq0 = 100; c.ts0 = 5000; c.counter0 = 0;
    m = mic_open(&c, mic_emit, &tx, err, sizeof err);
    CHECK(m != NULL, "mic_open: %s", err);
    if (!m) return;
    while (sent_frames < frames) {
        size_t k = frames - sent_frames < 333 ? frames - sent_frames : 333;   /* odd block size: framing is the mic's job */
        mic_push(m, pcm + sent_frames, k);
        sent_frames += k;
        while ((uint64_t)n < mic_get_stats(m)->packets) {   /* exactly what was sent (loopback delivery is not synchronous) */
            uint8_t d[2048], o[2048];
            size_t ol;
            long r = udp_recv_wait(rx, d, sizeof d, 2000);
            if (r <= 0) break;
            if (audio_pkt_open(WKEY, d, (size_t)r, o, sizeof o, &ol) != AUDIO_OK) { bad++; continue; }
            uint64_t cv = 0;
            for (int i = 0; i < 8; i++) cv |= (uint64_t)d[r - 8 + i] << (8 * i);
            if (n == 0) { if (rtp_seq(o) != 100 || rtp_ts(o) != 5000 || cv != 0) bad++; }
            else if (rtp_seq(o) != (uint16_t)(seq + 1) || rtp_ts(o) != ts + 320 || cv != ctr + 1) bad++;
            if (rtp_pt(o) != 100 || rtp_ssrc(o) != 99 || r > 1452) bad++;
            seq = rtp_seq(o); ts = rtp_ts(o); ctr = cv;
            pkts_add(&got, o + 12, ol - 12);
            n++;
        }
    }
    printf("mic: %zu frames in, %d datagrams, lookahead %d\n", frames, n, mic_lookahead(m));
    CHECK(bad == 0 && n == (int)(frames / 320) && (uint64_t)n == mic_get_stats(m)->packets, "mic: %d datagrams, %d bad", n, bad);
    CHECK(write_ogg_opus(P("mic_out.ogg"), 16000, 1, 0, &got, 960) == 0, "mic ogg");
    mic_close(m);
    pkts_free(&got);
    free(pcm);
    close(rx); close(tx.fd);
}

/* anti-replay: the relay drops packets whose authenticated counter was seen or is below the window, and packets whose
   (unauthenticated) RTP sequence number does not fit the counter */
static void rp_send(relay *r, unsigned i, uint16_t seq, uint64_t ctr, int64_t now)
{
    uint8_t d[RELAY_MAX_DGRAM];
    int n = phone_seal(KEY, 96, seq, (uint32_t)i * 1024u, 0x5eed, aac.buf + aac.off[i], aac.len[i], ctr, d, sizeof d);
    CHECK(n > 0, "replay: seal");
    if (n > 0) relay_input(r, d, (size_t)n, now);
}

static void t_replay(void)
{
    struct relay_cfg c = aac_cfg();
    audio_sink *s;
    c.strict_seq = 1;
    s = sink_wav_open(P("out_replay.wav"));
    char err[128] = "";
    relay *r = s ? relay_open(&c, s, err, sizeof err) : NULL;
    const struct relay_stats *st;
    uint8_t d[RELAY_MAX_DGRAM];
    int64_t now = 0;
    int n;
    unsigned i;
    CHECK(r != NULL, "replay: relay_open %s", err);
    if (!r) { if (s) sink_close(s); return; }
    for (i = 0; i < 10; i++, now += 21333) rp_send(r, i, (uint16_t)(65530u + i), 2000u + i, now);   /* seq wraps, counter does not */
    st = relay_get_stats(r);
    CHECK(st->replayed == 0 && st->replay_old == 0 && st->seq_mismatch == 0 && st->decrypt_fail == 0, "replay: clean start");
    /* the same datagram again */
    n = phone_seal(KEY, 96, (uint16_t)(65530u + 5), 5u * 1024u, 0x5eed, aac.buf + aac.off[5], aac.len[5], 2005u, d, sizeof d);
    relay_input(r, d, (size_t)n, now);
    CHECK(relay_get_stats(r)->replayed == 1, "replay: replayed datagram dropped");
    /* the same datagram with another sequence number (bytes 2..3 are outside the AAD: the tag still matches) */
    d[2] = 0x12; d[3] = 0x34;
    relay_input(r, d, (size_t)n, now);
    CHECK(relay_get_stats(r)->replayed == 2 && relay_get_stats(r)->reordered == 0, "replay: replay with altered seq dropped");
    /* reordering within the window: 11 before 10 */
    rp_send(r, 11, (uint16_t)(65530u + 11), 2011u, now); now += 21333;
    rp_send(r, 10, (uint16_t)(65530u + 10), 2010u, now); now += 21333;
    st = relay_get_stats(r);
    CHECK(st->replayed == 2 && st->replay_old == 0 && st->seq_mismatch == 0 && st->reordered == 1, "replay: reorder in the window "
          "accepted (replayed %llu old %llu mismatch %llu reordered %llu)", (unsigned long long)st->replayed,
          (unsigned long long)st->replay_old, (unsigned long long)st->seq_mismatch, (unsigned long long)st->reordered);
    /* the window moves on; a never-seen packet older than the window is dropped too */
    rp_send(r, 12, (uint16_t)(65530u + 12 + AUDIO_REPLAY_WINDOW + 20), 2012u + AUDIO_REPLAY_WINDOW + 20, now);
    rp_send(r, 13, (uint16_t)(65530u + 13), 2013u, now);
    CHECK(relay_get_stats(r)->replay_old == 1, "replay: packet older than the window dropped");
    /* a fresh counter with a sequence number that does not fit it */
    rp_send(r, 14, 777, 2012u + AUDIO_REPLAY_WINDOW + 21, now);
    CHECK(relay_get_stats(r)->seq_mismatch == 1, "replay: seq inconsistent with the counter dropped");
    /* the phone restarts its sequence numbers: followed after RELAY_SEQ_RELEARN new packets that agree */
    for (i = 0; i < RELAY_SEQ_RELEARN; i++)
        rp_send(r, 15 + i, (uint16_t)(100u + i), 2012u + AUDIO_REPLAY_WINDOW + 22 + i, now += 21333);
    st = relay_get_stats(r);
    CHECK(st->seq_mismatch == RELAY_SEQ_RELEARN && st->replayed == 2 && st->replay_old == 1, "replay: new offset learned after %u "
          "packets (mismatch %llu)", RELAY_SEQ_RELEARN, (unsigned long long)st->seq_mismatch);
    rp_send(r, 15 + RELAY_SEQ_RELEARN, (uint16_t)(100u + RELAY_SEQ_RELEARN), 2012u + AUDIO_REPLAY_WINDOW + 22 + RELAY_SEQ_RELEARN, now);
    CHECK(relay_get_stats(r)->seq_mismatch == RELAY_SEQ_RELEARN, "replay: the stream goes on with the new offset");
    relay_close(r);
    sink_close(s);
}

/* audio_strict_seq = no (the default): a seq that does not follow the counter is counted and the packet kept; replays still go */
static void t_replay_lenient(void)
{
    struct relay_cfg c = aac_cfg();
    audio_sink *s = sink_wav_open(P("out_replay2.wav"));
    char err[128] = "";
    relay *r = s ? relay_open(&c, s, err, sizeof err) : NULL;
    const struct relay_stats *st;
    uint8_t d[RELAY_MAX_DGRAM];
    int64_t now = 0;
    int n;
    unsigned i;
    CHECK(c.strict_seq == 0, "lenient: strict_seq off by default");
    CHECK(r != NULL, "lenient: relay_open %s", err);
    if (!r) { if (s) sink_close(s); return; }
    for (i = 0; i < 5; i++, now += 21333) rp_send(r, i, (uint16_t)(10u + i), 3000u + i, now);
    /* the phone skips sequence numbers (e.g. in silence): counted once, followed, kept */
    for (i = 5; i < 10; i++, now += 21333) rp_send(r, i, (uint16_t)(40u + i), 3000u + i, now);
    st = relay_get_stats(r);
    CHECK(st->seq_mismatch == 1 && st->replayed == 0 && st->malformed == 0, "lenient: one offset change counted once (%llu)",
          (unsigned long long)st->seq_mismatch);
    relay_tick(r, now + 5000000);
    st = relay_get_stats(r);
    CHECK(st->frames_out > 0, "lenient: the packets after the change reached the decoder (frames %llu)",
          (unsigned long long)st->frames_out);
    n = phone_seal(KEY, 96, 47, 7u * 1024u, 0x5eed, aac.buf + aac.off[7], aac.len[7], 3007u, d, sizeof d);
    relay_input(r, d, (size_t)n, now);
    CHECK(relay_get_stats(r)->replayed == 1, "lenient: the replay window still drops a replay");
    relay_close(r);
    sink_close(s);
}


/* ---------------------------------------------------------------- music rate servo (visit 6 live drive, 2026-12-04) */
#include "stretch.h"
#include <math.h>

/* a sink that records what the relay hands over and when (the virtual clock) */
struct fsink {
    audio_sink base;
    const int64_t *now;
    size_t n, cap;
    int64_t *t, *due;
    unsigned *frames;
    uint64_t total;
};
static int fsink_write(audio_sink *s, const int16_t *pcm, size_t frames, unsigned rate, unsigned ch, int64_t due)
{
    struct fsink *f = (struct fsink *)s;
    (void)pcm; (void)rate; (void)ch;
    if (f->n < f->cap) { f->t[f->n] = *f->now; f->due[f->n] = due; f->frames[f->n] = (unsigned)frames; f->n++; }
    f->total += frames;
    return 0;
}
static void fsink_close(audio_sink *s) { (void)s; }
static const struct audio_sink_ops FSINK_OPS = { fsink_write, NULL, NULL, fsink_close };

struct simcfg {
    unsigned latency_ms, servo_ppm;
    double slow_ppm;           /* the phone's packets come this much slower than their timestamps */
    double burst_at_s; unsigned burst_pk;   /* the phone sends the next burst_pk packets at once, then goes on (continuous stamps) */
    double jump_at_s; int jump_frames;      /* from here on the timestamps are shifted by this many frames (either sign) */
    double dur_s;
};
struct simout {
    struct relay_stats st;
    struct fsink fs;
    double *dep_t; double *dep_ms; size_t nd;   /* buffered time at each arrival */
};

static void sim_stream(const struct simcfg *c, struct simout *o)
{
    const int64_t fus = frame_us(1024, 48000);
    const double fs = (double)fus * (1.0 + c->slow_ppm / 1e6);
    const size_t K = (size_t)(c->dur_s * 1e6 / fs);
    const size_t kb = c->burst_pk ? (size_t)(c->burst_at_s * 1e6 / fs) : (size_t)-1, kj = c->jump_frames ? (size_t)(c->jump_at_s * 1e6 / fs) : (size_t)-1;
    struct relay_cfg rc = aac_cfg();
    int64_t now = 0;
    char err[128];
    relay *r;
    uint8_t d[RELAY_MAX_DGRAM];
    memset(o, 0, sizeof *o);
    o->fs.base.ops = &FSINK_OPS;
    o->fs.now = &now;
    o->fs.cap = K + 64;
    o->fs.t = calloc(o->fs.cap, sizeof(int64_t)); o->fs.due = calloc(o->fs.cap, sizeof(int64_t)); o->fs.frames = calloc(o->fs.cap, sizeof(unsigned));
    o->dep_t = calloc(K, sizeof(double)); o->dep_ms = calloc(K, sizeof(double));
    rc.latency_ms = c->latency_ms;
    rc.servo_max_ppm = c->servo_ppm;
    r = relay_open(&rc, &o->fs.base, err, sizeof err);
    CHECK(r != NULL, "servo sim: relay_open %s", err);
    if (!r) return;
    for (size_t k = 0; k < K; k++) {
        double idx = (double)k;
        int64_t at, due;
        int n;
        uint32_t ts = (uint32_t)(0xfffff000u + k * 1024u + (k >= kj ? (uint32_t)(int32_t)(c->jump_frames * 1024) : 0u));
        if (k >= kb && k < kb + c->burst_pk) idx = (double)kb;
        else if (k >= kb + c->burst_pk) idx = (double)(k - c->burst_pk);
        at = 1000000 + (int64_t)(idx * fs);
        while ((due = relay_next_due(r)) <= at) { if (due > now) now = due; relay_tick(r, now); }
        if (at > now) now = at;
        n = phone_seal(KEY, 96, (uint16_t)(65000u + k), ts, 0x5eed, aac.buf + aac.off[k % aac.n], aac.len[k % aac.n], 1000u + k, d, sizeof d);
        relay_input(r, d, (size_t)n, now);
        o->dep_t[o->nd] = (double)now / 1e6;
        o->dep_ms[o->nd++] = (double)relay_depth(r) * (double)fus / 1000.0;
    }
    o->st = *relay_get_stats(r);   /* before the drain at the end: the buffer runs dry there by design */
    for (int i = 0; i < 100000; i++) { int64_t due = relay_next_due(r); if (due > now + 2000000) break; if (due > now) now = due; relay_tick(r, now); }
    relay_close(r);
}
static void sim_free(struct simout *o) { free(o->fs.t); free(o->fs.due); free(o->fs.frames); free(o->dep_t); free(o->dep_ms); }

/* largest deviation of consecutive hand-over times from one frame, over writes i0..i1 */
static double sim_max_gap_err(const struct simout *o, size_t i0, size_t i1)
{
    double m = 0;
    for (size_t i = i0 + 1; i < i1 && i < o->fs.n; i++) {
        double e = fabs((double)(o->fs.due[i] - o->fs.due[i - 1]) - (double)frame_us(1024, 48000));
        if (e > m) m = e;
    }
    return m;
}

static void t_servo_drift_burst(void)
{
    /* the car's drain: the phone 0.18 % slow (47 -> 29 packets in 210 s without the servo), then a burst of 18 packets (380 ms) */
    struct simcfg c = { 1000, 3000, 1800.0, 300.0, 18, 0, 0, 700.0 };
    struct simout o, off;
    double dmin = 1e9, dmax = 0, pre_min = 1e9;
    sim_stream(&c, &o);
    CHECK(o.st.underruns == 0 && o.st.lost == 0 && o.st.concealed == 0, "servo drift+burst: no underrun (%llu), no loss (%llu)",
          (unsigned long long)o.st.underruns, (unsigned long long)o.st.lost);
    for (size_t i = 0; i < o.nd; i++) {
        if (o.dep_t[i] > 560.0) { if (o.dep_ms[i] < dmin) dmin = o.dep_ms[i]; if (o.dep_ms[i] > dmax) dmax = o.dep_ms[i]; }
        if (o.dep_t[i] > 30.0 && o.dep_t[i] < 300.0 && o.dep_ms[i] < pre_min) pre_min = o.dep_ms[i];
    }
    printf("servo: depth before the burst min %.0f ms, after settling %.0f..%.0f ms, ppm now %d (min %d max %d)\n", pre_min, dmin, dmax,
           o.st.servo_ppm, o.st.servo_ppm_min, o.st.servo_ppm_max);
    CHECK(dmin > 1000.0 - 100.0 && dmax < 1000.0 + 100.0 + 22.0, "servo: depth within +-100 ms of the target after settling (%.0f..%.0f)", dmin, dmax);
    CHECK(pre_min > 1000.0 - 200.0, "servo: the drain is held before the burst (min %.0f ms; 29 packets = 620 ms without it)", pre_min);
    CHECK(o.st.servo_ppm_max > 1000 && o.st.servo_ppm_max <= 3000 && o.st.servo_ppm_min >= -3000, "servo ppm within its clamp (%d..%d)",
          o.st.servo_ppm_min, o.st.servo_ppm_max);
    /* emitted frames per wall second over a late window: the DAC's 48000 */
    {
        uint64_t f1 = 0; double t0 = 0, t1 = 0;
        for (size_t i = 0; i < o.fs.n; i++) { if (o.fs.t[i] >= 560000000 && o.fs.t[i] < 690000000) { f1 += o.fs.frames[i]; if (!t0) t0 = (double)o.fs.t[i]; t1 = (double)o.fs.t[i]; } }
        double rate = (double)f1 / ((t1 - t0) / 1e6);
        CHECK(rate > 48000.0 * 0.997 && rate < 48000.0 * 1.003, "servo: %.0f output frames per second (48000 +-0.3 %%)", rate);
    }
    /* the same drift without the servo drains and the burst is never absorbed */
    c.servo_ppm = 0;
    sim_stream(&c, &off);
    {
        double m = 1e9;
        for (size_t i = 0; i < off.nd; i++) if (off.dep_t[i] > 30.0 && off.dep_t[i] < 300.0 && off.dep_ms[i] < m) m = off.dep_ms[i];
        CHECK(m < 800.0 && off.st.servo_ppm == 0 && off.st.splices == 0, "servo off: the buffer drains as in the car (min %.0f ms), no ppm", m);
    }
    sim_free(&o); sim_free(&off);
}

static void t_servo_splice(void)
{
    for (int back = 0; back < 2; back++) {
        /* depth 30 packets (640 ms target), the timestamps jump 18 frames (380 ms) forward / backward at 60 s */
        struct simcfg c = { 640, 3000, 0.0, 0, 0, 60.0, back ? -18 : 18, 120.0 };
        struct simout o;
        double e, mx = 0;
        size_t jw = 0;
        sim_stream(&c, &o);
        for (size_t i = 0; i < o.fs.n; i++) if (o.fs.t[i] > 60000000) { jw = i; break; }
        e = sim_max_gap_err(&o, 0, o.fs.n);
        for (size_t i = 0; i < o.nd; i++) if (o.dep_t[i] > 20.0 && o.dep_ms[i] > mx) mx = o.dep_ms[i];
        CHECK(o.st.splices == 1 && o.st.resyncs == 0, "splice %s: counted once (%llu), no resync (%llu)", back ? "backward" : "forward",
              (unsigned long long)o.st.splices, (unsigned long long)o.st.resyncs);
        CHECK(e < 1000.0, "splice %s: every packet due one frame after the previous within 1 ms (worst %.0f us, around write %zu)",
              back ? "backward" : "forward", e, jw);
        CHECK(o.st.underruns == 0 && o.st.lost == 0, "splice %s: no underrun / loss", back ? "backward" : "forward");
        CHECK(o.st.ev_resync == 2 && o.st.events >= 1, "splice %s: logged as a spliced event (%d)", back ? "backward" : "forward", o.st.ev_resync);
        sim_free(&o);
    }
}

static void t_servo_off_identical(void)
{
    size_t nev;
    struct ev *ev = plain_events(&aac, frame_us(1024, 48000), &nev);
    struct relay_cfg c = aac_cfg();
    struct relay_stats st;
    c.servo_max_ppm = 0;
    st = stream_to_wav(&c, &aac, ev, nev, 96, 1024, P("out_media_servo0.wav"));
    CHECK(files_equal(P("out_media.wav"), P("out_media_servo0.wav")) == 0 && st.servo_ppm == 0 && st.splices == 0,
          "servo off (max_ppm 0): the output is byte-identical to the plain path");
    free(ev);
}

static void t_stretch(void)
{
    static const int PPM[] = { 977, -977, 3000, -3000, 10000, 0 };
    for (size_t pi = 0; pi < sizeof PPM / sizeof PPM[0]; pi++) {
        stretcher sx;
        int16_t in[1024 * 2], out[(1024 + 1024 / 40 + 8) * 2];
        size_t total_in = 0, total_out = 0, n;
        double ph = 0;
        int maxd = 0, havelast = 0, lastv = 0, border_max = 0;
        stretch_init(&sx, 2);
        for (int pk = 0; pk < 400; pk++) {
            for (int i = 0; i < 1024; i++) {
                int16_t v = (int16_t)(10000.0 * sin(ph));
                ph += 2.0 * M_PI * 1000.0 / 48000.0;
                in[2 * i] = v; in[2 * i + 1] = (int16_t)(-v);
            }
            n = stretch_run(&sx, PPM[pi], in, 1024, out, sizeof out / sizeof out[0] / 2);
            total_in += 1024; total_out += n;
            for (size_t i = 0; i < n; i++) {
                if (havelast) {
                    int dd = abs(out[2 * i] - lastv);
                    if (dd > maxd) maxd = dd;
                    if (i == 0 && dd > border_max) border_max = dd;
                }
                lastv = out[2 * i]; havelast = 1;
            }
        }
        {
            double want = (double)total_in * (1.0 + PPM[pi] / 1e6);
            CHECK(fabs((double)total_out - want) <= 2.0, "stretch %d ppm: %zu frames out of %zu in (want %.1f)", PPM[pi], total_out, total_in, want);
        }
        /* a 1 kHz sine at 10000 moves at most 1309 per frame (in the stretched output at most 10 000 ppm less / more): no click at a border */
        CHECK(maxd <= 1330 && border_max <= 1330, "stretch %d ppm: no discontinuity (largest step %d, at a packet border %d)", PPM[pi], maxd, border_max);
    }
}

/* timestamp discontinuities (visit 6 live drive, 2026-12-04): an accepted packet whose timestamp is more than one frame off
   its sequence number is counted (tsjump, largest deviation) and kept as the last event; a clean stream counts none */
static void t_jitter_tsjump(void)
{
    struct jb_cfg c = { 48000, 1024, 1000, 0, 0, 0, 0, 0, 0, 0 };
    jb *j = jb_open(&c);
    uint8_t p[4] = { 1, 2, 3, 4 };
    const struct jb_stats *st;
    CHECK(j != NULL, "jb_open tsjump");
    if (!j) return;
    st = jb_get_stats(j);
    for (int i = 0; i < 20; i++) jb_put(j, (uint16_t)i, (uint32_t)i * 1024, p, 4, i * 21333);
    CHECK(st->tsjump == 0 && st->events == 0 && st->tsjump_max_us == 0, "jb tsjump: clean stream counts none");
    /* one frame of deviation is jitter of the stamp, not a jump */
    jb_put(j, 20, 20u * 1024 + 1024, p, 4, 21 * 21333);
    CHECK(st->tsjump == 0, "jb tsjump: exactly one frame is not counted (%llu)", (unsigned long long)st->tsjump);
    /* 4800 ticks = 100 ms late for seq 21 */
    CHECK(jb_put(j, 21, 21u * 1024 + 4800, p, 4, 22 * 21333) == JB_PUT_OK, "jb tsjump: still accepted");
    CHECK(st->tsjump == 1 && st->events == 1 && !st->ev_resync, "jb tsjump: counted (%llu)", (unsigned long long)st->tsjump);
    CHECK(st->tsjump_max_us == 100000 && st->ev_dev_us == 100000, "jb tsjump: deviation %lld us", (long long)st->ev_dev_us);
    CHECK(st->ev_seq == 21 && st->ev_got_ts == 21u * 1024 + 4800 && st->ev_exp_ts == 21u * 1024 && st->ev_depth == 21,
          "jb tsjump: event seq %u exp %u got %u depth %u", st->ev_seq, st->ev_exp_ts, st->ev_got_ts, st->ev_depth);
    /* early by 50 ms: negative sign kept in the event, the maximum stays the larger magnitude */
    jb_put(j, 22, 22u * 1024 - 2400, p, 4, 23 * 21333);
    CHECK(st->tsjump == 2 && st->ev_dev_us == -50000 && st->tsjump_max_us == 100000, "jb tsjump: early %lld us max %lld",
          (long long)st->ev_dev_us, (long long)st->tsjump_max_us);
    /* a resync is an event too, with its deviation */
    CHECK(jb_put(j, 9000, 9000u * 1024, p, 4, 24 * 21333) == JB_PUT_RESYNC, "jb tsjump: resync");
    CHECK(st->events == 3 && st->ev_resync && st->ev_seq == 9000 && st->tsjump == 2, "jb tsjump: resync event (%llu)",
          (unsigned long long)st->events);
    jb_close(j);
}

/* jitter buffer unit checks: underrun and restart, resync on a sequence jump */
static void t_jitter_unit(void)
{
    struct jb_cfg c = { 48000, 1024, 100, 0, 0, 0, 0, 0, 0, 0 };
    jb *j = jb_open(&c);
    struct jb_out o;
    uint8_t p[4] = { 1, 2, 3, 4 };
    int64_t now = 0;
    int got = 0;
    CHECK(j != NULL, "jb_open");
    if (!j) return;
    for (int i = 0; i < 10; i++) jb_put(j, (uint16_t)i, (uint32_t)i * 1024, p, 4, now + i * 21333);
    for (now = 0; now < 2000000; now += 1000) while (jb_get(j, now, &o) != JB_NONE) got++;
    CHECK(got == 10 && jb_get_stats(j)->underruns == 1, "jb: %d out, underruns %llu", got, (unsigned long long)jb_get_stats(j)->underruns);
    /* restart after the pause, continuing sequence numbers, later timestamps */
    jb_put(j, 10, 10 * 1024 + 480000, p, 4, now);
    CHECK(jb_next_due(j) == now + 100000, "jb restart: due after the latency");
    /* jump of 5000 sequence numbers: resync */
    CHECK(jb_put(j, 5010, 5010u * 1024, p, 4, now) == JB_PUT_RESYNC, "jb resync");
    CHECK(jb_put(j, 5010, 5010u * 1024, p, 4, now) == JB_PUT_DUP, "jb dup in buffer");
    CHECK(jb_put(j, 5011, 5011u * 1024, p, 2000, now) == JB_PUT_TOOBIG, "jb too big");
    jb_close(j);

    /* adaptive speech (Opus 20 ms, start 80 ms): running dry and the next packet following with no timestamp gap = late,
       target grows one packet per time; a pause of the phone (timestamp moved on) leaves it alone; fixed mode never grows */
    {
        struct jb_cfg a = { 48000, 960, 80, 1, 40, 300, 0, 0, 0, 0 };
        uint16_t seq = 0;
        uint32_t ts = 0;
        unsigned t0;
        j = jb_open(&a);
        CHECK(j != NULL, "jb_open adaptive");
        if (!j) return;
        now = 0;
        t0 = jb_target_ms(j);
        for (int round = 0; round < 3; round++) {
            for (int i = 0; i < 5; i++, seq++, ts += 960) jb_put(j, seq, ts, p, 4, now + i * 20000);
            for (int k = 0; k < 400; k++, now += 1000) while (jb_get(j, now, &o) != JB_NONE) {}
            /* dry; the next packet is the expected one, 300 ms late, same timestamp line */
        }
        CHECK(jb_get_stats(j)->underruns == 3 && jb_get_stats(j)->starved == 2 && jb_target_ms(j) == t0 + 40,
              "jb starved: underruns %llu starved %llu target %u -> %u", (unsigned long long)jb_get_stats(j)->underruns,
              (unsigned long long)jb_get_stats(j)->starved, t0, jb_target_ms(j));
        /* a pause: the phone stopped sending for 2 s, the timestamp moved on by that */
        jb_put(j, seq, ts + 96000, p, 4, now);
        CHECK(jb_get_stats(j)->starved == 2 && jb_target_ms(j) == t0 + 40, "jb pause does not grow: target %u", jb_target_ms(j));
        /* capped at max_ms */
        ts += 96000;
        for (int r = 0; r < 20; r++) {
            for (int k = 0; k < 600; k++, now += 1000) while (jb_get(j, now, &o) != JB_NONE) {}
            seq++; ts += 960;
            jb_put(j, seq, ts, p, 4, now);
        }
        CHECK(jb_get_stats(j)->starved == 22 && jb_target_ms(j) == 300, "jb starved growth capped: starved %llu target %u",
              (unsigned long long)jb_get_stats(j)->starved, jb_target_ms(j));
        jb_close(j);
    }
    {
        struct jb_cfg f = { 48000, 960, 80, 0, 0, 0, 0, 0, 0, 0 };
        j = jb_open(&f);
        CHECK(j != NULL, "jb_open fixed");
        if (!j) return;
        now = 0;
        jb_put(j, 0, 0, p, 4, now);
        for (int k = 0; k < 400; k++, now += 1000) while (jb_get(j, now, &o) != JB_NONE) {}
        jb_put(j, 1, 960, p, 4, now);
        CHECK(jb_get_stats(j)->starved == 0 && jb_target_ms(j) == 80, "jb fixed never grows: %u", jb_target_ms(j));
        jb_close(j);
    }
}

static void t_codec_unit(void)
{
    uint8_t asc[2];
    char err[128];
    struct codec_dec_cfg c = { AUDIO_CODEC_AAC_LC, 48000, 2, 0, NULL, 0, AAC_BACKEND_NVMEDIA };
    CHECK(codec_aac_lc_asc(48000, 2, asc) == 0 && asc[0] == 0x11 && asc[1] == 0x90, "ASC 48k stereo = 11 90");
    CHECK(codec_aac_lc_asc(44100, 2, asc) == 0 && asc[0] == 0x12 && asc[1] == 0x10, "ASC 44.1k stereo = 12 10");
    CHECK(codec_dec_open(&c, err, sizeof err) == NULL, "nvmedia stub reports unavailable");
    c.aac_backend = AAC_BACKEND_AUTO;
    {
        codec_dec *d = codec_dec_open(&c, err, sizeof err);
        CHECK(d && !strcmp(codec_dec_backend(d), "faad2"), "auto falls back to faad2");
        codec_dec_close(d);
    }
    {
        static const uint8_t eld[2] = { 0xf8, 0xe8 };   /* object type 31 escape (ELD): refused */
        c.asc = eld; c.asc_len = 2;
        CHECK(codec_dec_open(&c, err, sizeof err) == NULL, "non-LC ASC refused");
    }
}

int main(int argc, char **argv)
{
    if (argc >= 6 && !strcmp(argv[1], "cmp")) {
        struct cmp_result cr;
        long maxlag = argc > 6 ? atol(argv[6]) : 4096;
        int r = compare_files(argv[2], argv[3], atof(argv[4]), atol(argv[5]), maxlag, &cr);
        printf("%s\n", r == 0 ? "cmp ok" : "cmp FAILED");
        return r == 0 ? 0 : 1;
    }
    if (argc < 3 || strcmp(argv[1], "all")) { fprintf(stderr, "usage: test_audio all <dir> | cmp <ref> <out> <snr> <lendiff> [maxlag]\n"); return 2; }
    dir = argv[2];
    if (read_adts(P("media.aac"), &aac) != 0 || read_ogg_opus(P("s16.ogg"), &o16) != 0 || read_ogg_opus(P("s48.ogg"), &o48) != 0) {
        printf("FAIL: reference streams missing in %s\n", dir); return 1;
    }
    t_codec_unit();
    t_jitter_unit();
    t_jitter_tsjump();
    t_servo_drift_burst();
    t_servo_splice();
    t_stretch();
    t_replay();
    t_replay_lenient();
    t_media_clean();
    t_servo_off_identical();
    t_opus_clean(&o16, 16000, 48000, "s16_ref.wav", "out_s16.wav", 30.0);
    t_opus_clean(&o48, 48000, 48000, "s48_ref.wav", "out_s48.wav", 30.0);
    t_media_loss_reorder_dup();
    t_opus_loss_adaptive();
    t_wrong_key();
    t_fuzz();
    t_sink_udp();
    t_mic();
    pkts_free(&aac); pkts_free(&o16); pkts_free(&o48);
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
