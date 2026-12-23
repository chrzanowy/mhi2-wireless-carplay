/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Based on LIVI by Lasse Heitgres (https://github.com/f-io/LIVI), GPL-3.0-or-later */
/* Milestone 2 pieces in-process (no pairing, no phone simulator):
 *   h264 helpers on real x264 streams (SPS sizes with cropping, avcC, AVCC -> Annex B, malformed input)
 *   the main-screen path (video.c) on sealed records against a recording sink: decoder lifecycle, keyframe requests and their rate
 *   limit (virtual clock), busy decoder, 10 decode errors, size change, bad tag, oversize record; video_file output byte for byte
 *   video_nvss against the recording stand-in of libKD/libnvss_video (call order and fields), busy and failing decoder
 *   sink_nvaudio and the nvaudio microphone source against a stand-in libnvaudio (dlopen)
 *   HID reports decoded with the report layout parsed from the descriptors of info.c; the command port (ctl.c) to the event
 *   channel decrypted on the phone side
 *   modes, the HMI session and request files, PCM decoding, the new configuration keys
 * usage: test_media <scratch dir> <clip 800x480 baseline.h264> <clip 638x358 high.h264> <stub dir> */
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <netinet/in.h>
#include <unistd.h>

#include "ap_conf.h"
#include "ap_net.h"
#include "bplist.h"
#include "codec.h"
#include "ctl.h"
#include "events.h"
#include "h264.h"
#include "hid.h"
#include "hmi_ipc.h"
#include "info.h"
#include "media.h"
#include "mworker.h"
#include "statlog.h"
#include "tlog.h"
#include "modes.h"
#include "nvaudio.h"
#include "pair.h"
#include "pcrypto.h"
#include "phonelib.h"
#include "rtsp.h"
#include "softduck.h"
#include "tcheck.h"
#include "video.h"
#include "wlcp_log.h"

static const char *g_dir, *g_clip, *g_high, *g_stub;
static char g_p[512];
static const char *P(const char *name)
{
    snprintf(g_p, sizeof g_p, "%s/%s", g_dir, name);
    return g_p;
}

static uint8_t *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b;
    long sz;
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc((size_t)sz + 1);
    *n = fread(b, 1, (size_t)sz, f);
    fclose(f);
    return b;
}

static const uint8_t KEY[32] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32};

/* ---------------- h264 ---------------- */
static h264_stream g_s, g_h;

static void h264_tests(void)
{
    char err[128];
    const uint8_t *sps;
    size_t sl, al;
    h264_sps_info si;
    uint8_t ab[2048];
    int nl = 0;
    long r;
    CHECK(h264_load(g_clip, &g_s, err, sizeof err) == 0 && g_s.n >= 60, "800x480 clip loaded (%s)", err);
    CHECK(h264_load(g_high, &g_h, err, sizeof err) == 0 && g_h.n >= 10, "638x358 high clip loaded (%s)", err);
    CHECK(h264_avcc_first_sps(g_s.avcc, g_s.avcc_len, &sps, &sl) == 0 && h264_parse_sps(sps, sl, &si) == 0 && si.width == 800 &&
              si.height == 480 && si.profile == 66,
          "SPS baseline 800x480 (%ux%u profile %u)", si.width, si.height, si.profile);
    CHECK(h264_avcc_first_sps(g_h.avcc, g_h.avcc_len, &sps, &sl) == 0 && h264_parse_sps(sps, sl, &si) == 0 && si.width == 638 &&
              si.height == 358 && si.profile == 100 && (si.crop_right || si.crop_bottom),
          "SPS high profile with cropping 638x358 (%ux%u profile %u)", si.width, si.height, si.profile);
    sl = (size_t)g_s.avcc[6] << 8 | g_s.avcc[7];
    CHECK(h264_avcc_to_annexb(g_s.avcc, g_s.avcc_len, ab, sizeof ab, &al, &nl) == 0 && nl == 4 && !memcmp(ab, "\0\0\0\1", 4) &&
              (ab[4] & 0x1f) == 7 && (ab[4 + sl + 4] & 0x1f) == 8,
          "avcC -> 00 00 00 01 SPS 00 00 00 01 PPS");
    {
        uint8_t bad[16];
        memcpy(bad, g_s.avcc, 8);
        bad[0] = 2;
        CHECK(h264_avcc_to_annexb(bad, 8, ab, sizeof ab, &al, &nl) == -1, "avcC version 2 refused");
        CHECK(h264_avcc_to_annexb(g_s.avcc, 9, ab, sizeof ab, &al, &nl) == -1, "truncated avcC refused");
        CHECK(h264_avcc_to_annexb(g_s.avcc, g_s.avcc_len, ab, 10, &al, &nl) == -1, "avcC output too small refused");
        CHECK(h264_parse_sps((const uint8_t *)"\x68\x01\x02\x03", 4, &si) == -1, "a PPS is not an SPS");
    }
    {
        uint8_t *o = malloc(h264_annexb_bound(g_s.au_len[0]));
        r = h264_avcc_frame_to_annexb(g_s.au[0], g_s.au_len[0], 4, o, h264_annexb_bound(g_s.au_len[0]));
        CHECK(r == (long)g_s.au_len[0] && !memcmp(o, "\0\0\0\1", 4) && !memcmp(o + 4, g_s.au[0] + 4, 8), "AVCC (length 4) -> Annex B same size");
        {
            uint8_t two[] = {0, 3, 0x65, 1, 2, 0, 2, 0x41, 9}, exp[] = {0, 0, 0, 1, 0x65, 1, 2, 0, 0, 0, 1, 0x41, 9};
            CHECK(h264_avcc_frame_to_annexb(two, sizeof two, 2, o, 64) == (long)sizeof exp && !memcmp(o, exp, sizeof exp),
                  "NAL length 2: two units");
            two[1] = 9;
            CHECK(h264_avcc_frame_to_annexb(two, sizeof two, 2, o, 64) == -1, "length beyond the end refused");
            two[1] = 0;
            CHECK(h264_avcc_frame_to_annexb(two, sizeof two, 2, o, 64) == -1, "empty unit refused");
        }
        free(o);
    }
}

/* ---------------- recording video sink ---------------- */
typedef struct {
    video_sink base;
    char log[16384];
    size_t ll;
    int busy_left, fail_decodes, backlog_decodes;
    uint8_t *out;
    size_t olen, ocap;
    unsigned opens, closes, releases, shows, cfgs, frames;
    unsigned open_delay_ms; /* a slow decoder open (NVSS: ~480 ms) */
    video_format last;
} fsink;

static void flog(fsink *f, const char *s)
{
    size_t n = strlen(s);
    if (f->ll + n + 2 < sizeof f->log) {
        memcpy(f->log + f->ll, s, n);
        f->ll += n;
        f->log[f->ll++] = ' ';
        f->log[f->ll] = 0;
    }
}
static int fs_open(video_sink *s, const video_format *fm)
{
    fsink *f = (fsink *)s;
    char b[48];
    if (f->busy_left > 0) {
        f->busy_left--;
        flog(f, "busy");
        return VS_BUSY;
    }
    if (f->open_delay_ms) {
        struct timespec ts = {f->open_delay_ms / 1000u, (long)(f->open_delay_ms % 1000u) * 1000000L};
        nanosleep(&ts, NULL);
    }
    f->opens++;
    f->last = *fm;
    snprintf(b, sizeof b, "open%ux%u", fm->width, fm->height);
    flog(f, b);
    return VS_OK;
}
static unsigned g_fs_sleep_ms, g_fs_sleep_once_ms; /* thread tests: a slow decoder (g_fs_mx: the video thread reads them) */
static pthread_mutex_t g_fs_mx = PTHREAD_MUTEX_INITIALIZER;
static void fs_sleep(unsigned every_ms, unsigned once_ms)
{
    pthread_mutex_lock(&g_fs_mx);
    g_fs_sleep_ms = every_ms;
    g_fs_sleep_once_ms = once_ms;
    pthread_mutex_unlock(&g_fs_mx);
}
static int fs_decode(video_sink *s, const uint8_t *p, size_t n, int config)
{
    fsink *f = (fsink *)s;
    unsigned ms;
    pthread_mutex_lock(&g_fs_mx);
    ms = g_fs_sleep_once_ms ? g_fs_sleep_once_ms : g_fs_sleep_ms;
    if (!config)
        g_fs_sleep_once_ms = 0;
    pthread_mutex_unlock(&g_fs_mx);
    if (!config && ms) {
        struct timespec ts;
        ts.tv_sec = ms / 1000;
        ts.tv_nsec = (long)(ms % 1000) * 1000000L;
        nanosleep(&ts, NULL);
    }
    if (!config && f->fail_decodes > 0) {
        f->fail_decodes--;
        flog(f, "err");
        return (int)0x80000002u;
    }
    if (!config && f->backlog_decodes > 0) {
        f->backlog_decodes--;
        flog(f, "backlog");
        return VS_BACKLOG;
    }
    if (f->olen + n > f->ocap) {
        f->ocap = (f->olen + n) * 2;
        f->out = realloc(f->out, f->ocap);
    }
    memcpy(f->out + f->olen, p, n);
    f->olen += n;
    if (config)
        f->cfgs++;
    else
        f->frames++;
    if (config || f->frames <= 2)
        flog(f, config ? "cfg" : "frame");
    return 0;
}
static int fs_show(video_sink *s, int on)
{
    fsink *f = (fsink *)s;
    f->shows++;
    flog(f, on ? "show" : "hide");
    return 0;
}
static void fs_close(video_sink *s, const char *why)
{
    fsink *f = (fsink *)s;
    char b[64];
    f->closes++;
    snprintf(b, sizeof b, "close(%s)", why);
    flog(f, b);
}
static void fs_release(video_sink *s)
{
    fsink *f = (fsink *)s;
    f->releases++;
    flog(f, "release");
}
static void fs_destroy(video_sink *s) { (void)s; }
static const struct video_sink_ops FS_OPS = {"fake", fs_open, fs_decode, fs_show, fs_close, fs_release, fs_destroy, NULL};

static void fs_reset(fsink *f)
{
    free(f->out);
    memset(f, 0, sizeof *f);
    f->base.ops = &FS_OPS;
}

static unsigned g_kf;
static char g_kf_why[64];
static void want_kf(void *ctx, const char *why)
{
    (void)ctx;
    g_kf++;
    snprintf(g_kf_why, sizeof g_kf_why, "%s", why);
}

/* the phone's record stream of frames [from, to) of s, config first when cfg */
static uint8_t *records(const h264_stream *s, screen_dir *d, size_t from, size_t to, int cfg, size_t *len)
{
    static uint8_t rec[SCREEN_HDR + 0x100000];
    size_t cap = 1 << 20, n = 0, i;
    uint8_t *b = malloc(cap);
    int r;
    if (cfg) {
        r = phone_record(d, SCREEN_OP_CONFIG, 0, s->avcc, s->avcc_len, rec, sizeof rec);
        memcpy(b, rec, (size_t)r);
        n = (size_t)r;
    }
    for (i = from; i < to && i < s->n; i++) {
        r = phone_record(d, SCREEN_OP_FRAME, i * PHONE_NTP_STEP, s->au[i], s->au_len[i], rec, sizeof rec);
        if (n + (size_t)r + SCREEN_HDR > cap) {
            cap = (n + (size_t)r + SCREEN_HDR) * 2;
            b = realloc(b, cap);
        }
        memcpy(b + n, rec, (size_t)r);
        n += (size_t)r;
        if (i % 15 == 14) {
            r = phone_record(d, SCREEN_OP_KEEPALIVE, 0, NULL, 0, rec, sizeof rec);
            memcpy(b + n, rec, (size_t)r);
            n += (size_t)r;
        }
    }
    *len = n;
    return b;
}

/* feeds in uneven chunks; one virtual frame time (33 ms) per frame record */
static int feed(ap_video *v, const uint8_t *b, size_t n, uint64_t *now)
{
    static const size_t CH[] = {1, 7, 127, 128, 129, 1000, 4096, 65536, 3};
    size_t off = 0, k = 0;
    int r = 0;
    while (off < n && !r) {
        size_t c = CH[k++ % (sizeof CH / sizeof CH[0])];
        if (c > n - off)
            c = n - off;
        r = video_feed(v, b + off, c, *now);
        off += c;
        *now += 3;
        video_tick(v, *now);
    }
    return r;
}

/* expected Annex B for frames [from, n): SPS/PPS + every unit */
static uint8_t *expect(const h264_stream *s, size_t from, size_t *len)
{
    size_t cap = 1 << 22, n = 0, i, al;
    uint8_t *b = malloc(cap);
    int nl;
    h264_avcc_to_annexb(s->avcc, s->avcc_len, b, cap, &al, &nl);
    n = al;
    for (i = from; i < s->n; i++) {
        long r = h264_avcc_frame_to_annexb(s->au[i], s->au_len[i], 4, b + n, cap - n);
        n += (size_t)r;
    }
    *len = n;
    return b;
}

static void video_tests(void)
{
    static ap_video v;
    static fsink f;
    ap_video_cfg c;
    screen_dir d;
    uint8_t *b, *e;
    size_t n, en;
    uint64_t now = 1000;
    memset(&c, 0, sizeof c);
    c.want_keyframe = want_kf;
    c.fallback_w = 800;
    c.fallback_h = 480;
    c.max_record = 512 * 1024;
    fs_reset(&f);
    CHECK(video_init(&v, &f.base, &c) == 0, "video_init");

    /* clean stream: config, IDR first; everything decoded, byte for byte */
    video_stream_start(&v, KEY);
    screen_dir_init(&d, KEY);
    b = records(&g_s, &d, 0, g_s.n, 1, &n);
    g_kf = 0;
    CHECK(feed(&v, b, n, &now) == 0, "clean stream fed");
    free(b);
    e = expect(&g_s, 0, &en);
    CHECK(f.olen == en && !memcmp(f.out, e, en), "decoder got SPS/PPS + every access unit in Annex B (%zu vs %zu bytes)", f.olen, en);
    free(e);
    CHECK(!strncmp(f.log, "open800x480 cfg frame show frame ", 33), "order: open, SPS/PPS, first frame, show, frames (%.60s)", f.log);
    CHECK(f.opens == 1 && f.cfgs == 1 && f.frames == g_s.n && f.shows == 1 && g_kf == 0, "one open, one config, %zu frames, no keyframe request",
          g_s.n);
    CHECK(v.st.keepalives == g_s.n / 15 && v.st.keyframes == (g_s.n + 29) / 30, "keep-alives and keyframes counted");
    video_stream_end(&v, "test");
    CHECK(f.releases == 1 && strstr(f.log, "close(test) release"), "stream end: close, release");

    /* frame before any config; then a config and P-frames first: dropped, keyframe requested at most once per second */
    fs_reset(&f);
    g_kf = 0;
    video_stream_start(&v, KEY);
    screen_dir_init(&d, KEY);
    b = records(&g_s, &d, 1, 2, 0, &n);
    feed(&v, b, n, &now);
    free(b);
    CHECK(v.st.drop_no_config == 1 && g_kf == 1 && !strcmp(g_kf_why, "no config"), "no config: dropped, keyframe requested");
    {
        uint64_t t0 = now;
        b = records(&g_s, &d, 2, 30, 1, &n); /* config + P-frames 2..29 */
        feed(&v, b, n, &now);
        free(b);
        CHECK(v.st.drop_wait_idr == 28 && f.opens == 1 && f.frames == 0, "P-frames dropped while waiting for an IDR (%llu)", v.st.drop_wait_idr);
        CHECK(g_kf >= 1 && g_kf <= 2 + (now - t0) / 1000 && v.kf_pending, "keyframe requests rate limited: %u in %llu virtual ms, one pending",
              g_kf, (unsigned long long)(now - t0));
    }
    {
        unsigned before = g_kf;
        now += 1001;
        video_tick(&v, now);
        CHECK(g_kf == before + 1 && !strcmp(g_kf_why, "waiting for IDR"), "pending request fires when the window ends");
        now += 5000;
        video_tick(&v, now);
        CHECK(g_kf == before + 1, "nothing more while nothing new is pending");
    }
    b = records(&g_s, &d, 30, 40, 0, &n);
    feed(&v, b, n, &now);
    free(b);
    CHECK(f.frames == 10 && f.cfgs == 1 && f.shows == 1 && !v.wait_idr, "IDR: SPS/PPS, then 10 frames, shown");
    video_stream_end(&v, "test");

    /* busy decoder: frames dropped, one report, a new try only after busy_retry_ms; then it opens and an IDR is awaited */
    fs_reset(&f);
    f.busy_left = 1;
    g_kf = 0;
    video_stream_start(&v, KEY);
    screen_dir_init(&d, KEY);
    b = records(&g_s, &d, 0, 30, 1, &n);
    feed(&v, b, n, &now);
    free(b);
    CHECK(v.busy && f.opens == 0 && v.st.drop_busy == 30 && v.st.busy_reports == 1, "busy: 30 frames dropped, reported once (%llu)",
          v.st.drop_busy);
    CHECK(!strcmp(f.log, "busy "), "open tried once within the retry time (%s)", f.log);
    now += 1100;
    b = records(&g_s, &d, 30, 40, 0, &n);
    feed(&v, b, n, &now);
    free(b);
    CHECK(v.open && !v.busy && f.opens == 1 && f.frames == 10 && !strncmp(f.log, "busy open800x480 cfg frame show", 31),
          "decoder free again: opened at the IDR, 10 frames (%u, %s)", f.frames, f.log);
    video_stream_end(&v, "test");

    /* ten decode errors in a row: reset (close), wait for an IDR, keyframe request; then back */
    fs_reset(&f);
    g_kf = 0;
    video_stream_start(&v, KEY);
    screen_dir_init(&d, KEY);
    b = records(&g_s, &d, 0, 5, 1, &n);
    feed(&v, b, n, &now);
    free(b);
    f.fail_decodes = 10;
    b = records(&g_s, &d, 5, 30, 0, &n);
    feed(&v, b, n, &now);
    free(b);
    CHECK(v.st.resets == 1 && f.closes == 1 && strstr(f.log, "close(decode errors)") && g_kf == 1 && !strcmp(g_kf_why, "decode errors"),
          "10 errors: decoder reset, keyframe requested (%s)", g_kf_why);
    CHECK(v.open && f.opens == 2 && v.wait_idr && v.st.drop_wait_idr == 15 && f.shows == 1,
          "after the reset: reopened at the next frame (as the reference), P-frames dropped until an IDR, layer not shown (%llu)",
          v.st.drop_wait_idr);
    b = records(&g_s, &d, 30, 32, 0, &n);
    feed(&v, b, n, &now);
    free(b);
    CHECK(v.open && f.opens == 2 && f.cfgs == 2 && f.shows == 2, "reopened at the IDR: SPS/PPS again, shown again");

    /* decoder backlog (VS_BACKLOG: still busy at the end of the backend's budget): one alone is only counted; two in a row stop
       the P-frames until the next IDR (no decode call for them), with a rate-limited keyframe request; no reset */
    video_stream_end(&v, "test");
    fs_reset(&f);
    g_kf = 0;
    video_stream_start(&v, KEY);
    screen_dir_init(&d, KEY);
    b = records(&g_s, &d, 0, 5, 1, &n);
    feed(&v, b, n, &now);
    free(b);
    f.backlog_decodes = 1;
    b = records(&g_s, &d, 5, 8, 0, &n);
    feed(&v, b, n, &now);
    free(b);
    CHECK(v.st.backlogs == 1 && !v.wait_idr && f.frames == 7 && g_kf == 0, "one backlog: counted, the stream goes on (%u frames)", f.frames);
    f.backlog_decodes = 2;
    b = records(&g_s, &d, 8, 30, 0, &n);
    feed(&v, b, n, &now);
    free(b);
    CHECK(v.st.backlogs == 3 && v.wait_idr && v.st.drop_wait_idr == 20 && f.frames == 7 && v.st.resets == 0,
          "two backlogs in a row: the 20 P-frames after them dropped without a decode call, no reset (%llu)", v.st.drop_wait_idr);
    CHECK(g_kf == 1 && !strcmp(g_kf_why, "decoder backlog"), "keyframe requested once through the rate limit (%u, %s)", g_kf, g_kf_why);
    b = records(&g_s, &d, 30, 33, 0, &n);
    feed(&v, b, n, &now);
    free(b);
    CHECK(!v.wait_idr && !v.backlog && f.frames == 10, "the IDR decodes and the stream goes on (%u frames)", f.frames);
    video_stream_end(&v, "test");
    fs_reset(&f);
    video_stream_start(&v, KEY);
    screen_dir_init(&d, KEY);
    b = records(&g_s, &d, 0, 3, 1, &n);
    feed(&v, b, n, &now);
    free(b);

    /* main_keyframe_frames: after N decoded non-IDR pictures in a row a "periodic" keyframe request (rate limit applies);
       an IDR starts the count again */
    video_stream_end(&v, "test");
    fs_reset(&f);
    {
        ap_video_cfg c3 = c;
        static ap_video v3;
        c3.keyframe_frames = 5;
        CHECK(video_init(&v3, &f.base, &c3) == 0, "periodic video_init");
        g_kf = 0;
        video_stream_start(&v3, KEY);
        screen_dir_init(&d, KEY);
        b = records(&g_s, &d, 0, 5, 1, &n); /* IDR + 4 P-frames: below N */
        feed(&v3, b, n, &now);
        free(b);
        CHECK(g_kf == 0 && v3.since_key == 4, "4 P-frames after the IDR: no request (%u, %u)", g_kf, v3.since_key);
        b = records(&g_s, &d, 5, 6, 0, &n); /* the 5th */
        feed(&v3, b, n, &now);
        free(b);
        CHECK(g_kf == 1 && !strcmp(g_kf_why, "periodic") && v3.since_key == 0, "5th P-frame: periodic request (%u, %s)", g_kf, g_kf_why);
        b = records(&g_s, &d, 6, 30, 0, &n); /* 24 more P-frames: requests only through the rate limit */
        feed(&v3, b, n, &now);
        free(b);
        CHECK(g_kf >= 1 && v3.st.kf_requests == g_kf && f.frames == 30, "more requests only through the rate limit (%u)", g_kf);
        b = records(&g_s, &d, 30, 31, 0, &n); /* IDR */
        feed(&v3, b, n, &now);
        free(b);
        CHECK(v3.since_key == 0 && !v3.kf_pending, "the IDR resets the count and answers the pending request");
        video_stream_end(&v3, "test");
        video_free(&v3);
    }
    fs_reset(&f);
    video_stream_start(&v, KEY);
    screen_dir_init(&d, KEY);
    b = records(&g_s, &d, 0, 3, 1, &n);
    feed(&v, b, n, &now);
    free(b);

    /* a new config with another size closes the decoder; it opens again with the new size */
    b = records(&g_h, &d, 0, 3, 1, &n);
    feed(&v, b, n, &now);
    free(b);
    CHECK(strstr(f.log, "close(resolution change) open638x358 cfg") && f.last.width == 638 && f.last.height == 358,
          "size change: close, open 638x358, SPS/PPS (%s)", f.log + (f.ll > 120 ? f.ll - 120 : 0));
    video_stream_end(&v, "test");

    /* a record larger than the limit is skipped (its nonce counted), the next sealed frame still opens; a bad tag ends it */
    fs_reset(&f);
    {
        ap_video_cfg c2 = c;
        static ap_video v2;
        static uint8_t big[600 * 1024], rec[SCREEN_HDR + 600 * 1024 + 64];
        int r;
        c2.max_record = 256 * 1024;
        CHECK(video_init(&v2, &f.base, &c2) == 0, "small video_init");
        video_stream_start(&v2, KEY);
        screen_dir_init(&d, KEY);
        b = records(&g_s, &d, 0, 1, 1, &n);
        feed(&v2, b, n, &now);
        free(b);
        memset(big, 0, sizeof big); /* never opened: only its size matters */
        r = phone_record(&d, SCREEN_OP_FRAME, 0, big, 300 * 1024, rec, sizeof rec);
        CHECK(video_feed(&v2, rec, (size_t)r, now) == 0 && v2.st.oversize == 1, "oversize record skipped");
        b = records(&g_s, &d, 1, 3, 0, &n);
        CHECK(feed(&v2, b, n, &now) == 0 && v2.st.frames == 3, "the next sealed frames still open (%llu frames)", v2.st.frames);
        free(b);
        b = records(&g_s, &d, 3, 4, 0, &n);
        b[n - 1] ^= 0x55;
        CHECK(video_feed(&v2, b, n, now) == -1 && v2.dead, "bad tag: stream broken");
        CHECK(video_feed(&v2, b, 10, now) == -1, "and stays broken");
        free(b);
        video_stream_end(&v2, "test");
        /* an unknown opcode (3, body >= 16 bytes: it may be sealed) ends the stream too, whatever its size */
        for (int bigrec = 0; bigrec < 2; bigrec++) {
            video_stream_start(&v2, KEY);
            screen_dir_init(&d, KEY);
            b = records(&g_s, &d, 0, 1, 1, &n);
            feed(&v2, b, n, &now);
            free(b);
            r = phone_record(&d, 3, 0, big, bigrec ? 300 * 1024 : 40, rec, sizeof rec);
            CHECK(video_feed(&v2, rec, (size_t)r, now) == -1 && v2.dead && v2.st.unknown == 1, "unknown opcode (%s): stream broken",
                  bigrec ? "above the limit" : "small");
            video_stream_end(&v2, "test");
        }
        video_free(&v2);
    }
    video_free(&v);
    fs_reset(&f);
}

/* video_file backend through the pipeline */
static void video_file_tests(void)
{
    static ap_video v;
    char err[100];
    video_sink *s = video_file_create(P("main.h264"), err, sizeof err);
    ap_video_cfg c;
    screen_dir d;
    uint8_t *b, *e, *got;
    size_t n, en, gn;
    uint64_t now = 0;
    memset(&c, 0, sizeof c);
    CHECK(s && video_init(&v, s, &c) == 0, "video_file backend");
    video_stream_start(&v, KEY);
    screen_dir_init(&d, KEY);
    b = records(&g_s, &d, 0, g_s.n, 1, &n);
    feed(&v, b, n, &now);
    free(b);
    video_stream_end(&v, "test");
    e = expect(&g_s, 0, &en);
    got = slurp(P("main.h264"), &gn);
    CHECK(got && gn == en && !memcmp(got, e, en), "video_file: the Annex B file equals the expected stream (%zu vs %zu)", gn, en);
    free(e);
    free(got);
    video_free(&v);
    s->ops->destroy(s);
}

/* ---------------- nvss backend against the stand-in libraries ---------------- */
static char *log_text(const char *path)
{
    size_t n;
    uint8_t *b = slurp(path, &n);
    if (!b)
        return calloc(1, 1);
    b[n] = 0;
    return (char *)b;
}

static int count_of(const char *t, const char *needle)
{
    int k = 0;
    const char *p = t;
    while ((p = strstr(p, needle)) != NULL) {
        k++;
        p += strlen(needle);
    }
    return k;
}

static void nvss_tests(void)
{
    static ap_video v;
    video_nvss_cfg nc;
    video_sink *s;
    ap_video_cfg c;
    screen_dir d;
    char err[100], *t;
    uint8_t *b;
    size_t n;
    uint64_t now = 0;
    const char *first;
    size_t mark;
    memset(&nc, 0, sizeof nc);
    snprintf(nc.kd_lib, sizeof nc.kd_lib, "%s/libKD.so", g_stub);
    snprintf(nc.nvss_lib, sizeof nc.nvss_lib, "%s/libnvss_video.so", g_stub);
    nc.layer = 59;
    nc.x = 8;
    nc.y = 0;
    nc.w = 784;
    nc.h = 470;
    nc.fps = 30;
    setenv("FAKE_LOG", P("nv.log"), 1);
    unsetenv("FAKE_FAIL");
    s = video_nvss_create(&nc, err, sizeof err);
    memset(&c, 0, sizeof c);
    c.want_keyframe = want_kf;
    c.busy_retry_ms = 500;
    CHECK(s && video_init(&v, s, &c) == 0, "nvss backend created");
    video_stream_start(&v, KEY);
    screen_dir_init(&d, KEY);
    b = records(&g_s, &d, 0, 31, 1, &n);
    feed(&v, b, n, &now);
    free(b);
    video_stream_end(&v, "test");
    t = log_text(P("nv.log"));
    first = "kdInitializeNV\nopen out=0 b8=100 b9=1 layer=59 n=8\nconfigure 800x480 fps=30\nget\n"
            "set valid=1 src=0,0,800,480 dst=8,0,784,470 apply=0 hide=0\ndecode flag=0 len=";
    CHECK(!strncmp(t, first, strlen(first)), "open sequence: kdInitializeNV, open (layer 59), configure, rectangles, SPS/PPS first");
    CHECK(strstr(t, "nal=7 ms=33\ndecode flag=1 ") && count_of(t, "decode flag=1 ") == 31, "SPS/PPS (flag 0) then 31 pictures (flag 1)");
    CHECK(strstr(t, "decode flag=1 len=") && strstr(strstr(t, "decode flag=1 "), "get\nset valid=1 src=0,0,800,480 dst=8,0,784,470 apply=1 hide=0"),
          "layer shown (apply=1 hide=0) after the first picture");
    {
        size_t l = strlen(t);
        const char *end = "apply=1 hide=1\nclose frames=31\nkdTerminateNV\n";
        CHECK(l > strlen(end) && !strcmp(t + l - strlen(end), end), "end: hide, NvSSVideoClose, kdTerminateNV (%s)", l > 60 ? t + l - 60 : t);
    }
    CHECK(count_of(t, "kdInitializeNV") == 1, "libKD initialised once per stream");
    free(t);
    {
        char *ml = log_text(P("media.log"));
        CHECK(count_of(ml, "video nvss: NvSSVideoOpen took ") == 1 && count_of(ml, "video nvss: NvSSVideoClose took ") == 1 &&
                  count_of(ml, "video nvss: kdTerminateNV took ") == 1 && count_of(ml, "video nvss: kdInitializeNV took ") == 1,
              "durations of init, open, close and terminate logged once each");
        free(ml);
    }

    /* busy: NvSSVideoOpen fails while wired CarPlay holds the decoder; frames dropped; later it opens */
    t = log_text(P("nv.log"));
    mark = strlen(t);
    free(t);
    setenv("FAKE_FAIL", "open", 1);
    video_stream_start(&v, KEY);
    screen_dir_init(&d, KEY);
    b = records(&g_s, &d, 0, 30, 1, &n);
    feed(&v, b, n, &now);
    free(b);
    CHECK(v.busy && !v.open && v.st.drop_busy >= 30, "busy decoder: frames dropped, session untouched");
    unsetenv("FAKE_FAIL");
    now += 600;
    g_kf = 0;
    b = records(&g_s, &d, 30, 45, 0, &n);
    feed(&v, b, n, &now);
    free(b);
    CHECK(v.open && !v.busy && v.st.decoded == 15, "decoder free: opened at the IDR, 15 pictures (%llu)", v.st.decoded);
    /* ten failing decodes: reset (hide + close), libKD kept */
    setenv("FAKE_FAIL", "decode", 1);
    b = records(&g_s, &d, 45, 60, 0, &n);
    feed(&v, b, n, &now);
    free(b);
    unsetenv("FAKE_FAIL");
    CHECK(v.st.resets == 1 && v.wait_idr && v.st.drop_wait_idr == 5, "10 decode errors: decoder reset, waiting for an IDR (%llu)",
          v.st.drop_wait_idr);
    video_stream_end(&v, "test");
    t = log_text(P("nv.log"));
    CHECK(strlen(t) > mark && count_of(t + mark, "close frames=") == 2 && count_of(t + mark, "kdInitializeNV") == 1 &&
              count_of(t + mark, "kdTerminateNV") == 1 && count_of(t + mark, "open out=0") == 3,
          "busy run: opens busy, free, after the reset; closes at the reset and the end; one KD init and terminate");
    free(t);
    {
        char *ml = log_text(P("media.log"));
        CHECK(count_of(ml, "video nvss: NvSSVideoOpen took ") == 1 && count_of(ml, "video nvss: NvSSVideoClose took ") == 1,
              "durations still logged only once after more opens and closes");
        free(ml);
    }
    video_free(&v);
    s->ops->destroy(s);

    /* review B N-R6: a slow dmdt (0.4 s, beyond DMDT_WAIT_MS) never makes a later call be skipped: they are queued, run in order
       by the tick, and flushed (bounded) at destroy */
    {
        char sh[400], out[300], body[800];
        FILE *f;
        int k;
        snprintf(sh, sizeof sh, "%s", P("slow-dmdt.sh"));
        snprintf(out, sizeof out, "%s", P("dmdt.calls"));
        unlink(out);
        snprintf(body, sizeof body, "#!/bin/sh\n/bin/sleep 0.4\necho \"$*\" >> %s\n", out);
        f = fopen(sh, "w");
        if (f) {
            fputs(body, f);
            fclose(f);
        }
        chmod(sh, 0755);
        memset(&nc, 0, sizeof nc);
        snprintf(nc.kd_lib, sizeof nc.kd_lib, "%s/libKD.so", g_stub);
        snprintf(nc.nvss_lib, sizeof nc.nvss_lib, "%s/libnvss_video.so", g_stub);
        nc.layer = 59;
        nc.fps = 30;
        nc.dmdt = 1;
        nc.dmdt_ctx = 74;
        nc.dmdt_restore = 72;
        snprintf(nc.dmdt_path, sizeof nc.dmdt_path, "%s", sh);
        s = video_nvss_create(&nc, err, sizeof err);
        CHECK(s && video_init(&v, s, &c) == 0, "nvss backend with dmdt created");
        video_stream_start(&v, KEY);
        screen_dir_init(&d, KEY);
        b = records(&g_s, &d, 0, 3, 1, &n);
        feed(&v, b, n, &now);
        free(b);
        video_stream_end(&v, "test"); /* show: dc + sc CTX; close: sc RESTORE, while dc still runs */
        for (k = 0; k < 300; k++) {
            struct timespec ts = {0, 10000000L};
            t = log_text(out);
            if (count_of(t, "\n") >= 3) {
                free(t);
                break;
            }
            free(t);
            s->ops->tick(s);
            nanosleep(&ts, NULL);
        }
        t = log_text(out);
        CHECK(!strcmp(t, "dc 74 59\nsc 0 74\nsc 0 72\n"), "slow dmdt: dc, sc CTX and the restore all run, in order (%s)", t);
        free(t);
        unlink(out);
        video_stream_start(&v, KEY);
        screen_dir_init(&d, KEY);
        b = records(&g_s, &d, 0, 3, 1, &n);
        feed(&v, b, n, &now);
        free(b);
        video_stream_end(&v, "test");
        video_free(&v);
        s->ops->destroy(s); /* queued calls flushed at destroy (bounded) */
        {
            struct timespec ts = {0, 600000000L};
            nanosleep(&ts, NULL); /* the last spawned dmdt finishes on its own */
        }
        t = log_text(out);
        CHECK(!strcmp(t, "dc 74 59\nsc 0 74\nsc 0 72\n"), "slow dmdt at exit: the restore is not lost (%s)", t);
        free(t);
    }

    /* missing library: open reports an error, never crashes */
    memset(&nc, 0, sizeof nc);
    snprintf(nc.kd_lib, sizeof nc.kd_lib, "%s/nonexistent.so", g_stub);
    snprintf(nc.nvss_lib, sizeof nc.nvss_lib, "%s/nonexistent.so", g_stub);
    s = video_nvss_create(&nc, err, sizeof err);
    {
        video_format fm = {800, 480, 30};
        CHECK(s && s->ops->open(s, &fm) == VS_ERR, "missing libraries: VS_ERR");
        s->ops->destroy(s);
    }
}

/* ---------------- nvaudio ---------------- */
static void nva_sleep_ms(unsigned ms)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    nanosleep(&ts, NULL);
}

static void nvaudio_tests(void)
{
    char lib[400], err[120], *t, exp[2048];
    struct sink_nvaudio_cfg nc;
    struct sink_nvaudio_stats st;
    struct source_nvaudio_stats ss;
    audio_sink *s;
    audio_source *src;
    int16_t pcm[2048 * 2];
    long r;
    int i;
    size_t n;
    snprintf(lib, sizeof lib, "%s/libnvaudio.so", g_stub);
    remove(P("nva.log"));
    setenv("FAKE_NVA_LOG", P("nva.log"), 1);
    unsetenv("FAKE_NVA_FAIL");
    unsetenv("FAKE_NVA_WRITE");
    for (i = 0; i < 2048 * 2; i++)
        pcm[i] = (int16_t)(i * 7);
    memset(&nc, 0, sizeof nc);
    nc.lib = lib;
    nc.connection = "MPL5";
    s = sink_nvaudio_open(&nc, err, sizeof err);
    CHECK(s != NULL, "sink_nvaudio opened (%s)", s ? "" : err);
    if (!s)
        return;
    /* MPL5 is 48 kHz stereo 16-bit, 256-frame fragments: 2048 frames = 8 fragments, written by the thread */
    CHECK(sink_write(s, pcm, 1024, 48000, 2, 0) == 0 && sink_write(s, pcm, 1024, 48000, 2, 0) == 0, "two blocks queued");
    CHECK(sink_nvaudio_wait_idle(s, 2000) == 0, "writer thread idle");
    sink_nvaudio_get_stats(s, &st);
    CHECK(st.opens == 1 && st.writes == 8 && st.frames == 2048 && st.converter == 0 && st.native_rate == 48000 &&
              st.fragment_frames == 256 && st.fragments == 8,
          "48 kHz stereo straight: 8 fragments of 256 frames (%llu writes)", (unsigned long long)st.writes);
    /* 24 kHz mono: reopened, the library's converter (set_pcm_info) and 128 input frames per fragment */
    CHECK(sink_write(s, pcm, 960, 24000, 1, 0) == 0, "format change queued");
    CHECK(sink_nvaudio_wait_idle(s, 2000) == 0, "writer thread idle again");
    sink_nvaudio_get_stats(s, &st);
    CHECK(st.opens == 2 && st.frames == 3008 && st.writes == 15 && st.converter == 1 && st.fragment_frames == 128,
          "stats: 2 opens, 3008 frames, 15 fragments, converter on (%llu/%llu/%d)", (unsigned long long)st.frames,
          (unsigned long long)st.writes, st.converter);
    CHECK(st.prio_status == NVA_PRIO_NONE && !strcmp(nvaudio_prio_text(st.prio_status), "not asked"),
          "thread_prio 0: the writer's priority not touched (%d)", st.prio_status);
    sink_close(s);
    t = log_text(P("nva.log"));
    n = (size_t)snprintf(exp, sizeof exp, "open MPL5\ninfo MPL5\nmeta MPL5 mask=0xc0 codec=1 bits=16 rate=48000 bitrate=1536000\n");
    for (i = 0; i < 8; i++)
        n += (size_t)snprintf(exp + n, sizeof exp - n, "write MPL5 1024\n");
    n += (size_t)snprintf(exp + n, sizeof exp - n,
                          "close MPL5\nopen MPL5\ninfo MPL5\nsrc MPL5 24000 2 1\ninfo MPL5\n"
                          "meta MPL5 mask=0x20 codec=1 bits=16 rate=24000 bitrate=384000\n");
    for (i = 0; i < 7; i++)
        n += (size_t)snprintf(exp + n, sizeof exp - n, "write MPL5 256\n");
    snprintf(exp + n, sizeof exp - n, "close MPL5\n");
    CHECK(!strcmp(t, exp), "call order: open(name), info, metadata, whole fragments with a timeout, close; reopen with the "
                           "converter on a format change (%s)", t);
    free(t);

    /* same rate, other channel count, format wide: our own channel map; a 32-bit connection gets widened samples */
    remove(P("nva.log"));
    setenv("FAKE_NVA_FMT_TEL2", "16000/1/4/160/4", 1);
    nc.format = NVA_FMT_WIDE;
    nc.connection = "ANN3";
    nc.thread_prio = 18;
    s = sink_nvaudio_open(&nc, err, sizeof err);
    CHECK(s && sink_write(s, pcm, 512, 48000, 1, 0) == 0 && sink_nvaudio_wait_idle(s, 2000) == 0, "ANN3 mono into stereo");
    if (s) {
        sink_nvaudio_get_stats(s, &st);
        CHECK(st.converter == 2 && st.writes == 2, "own channel map, 2 fragments (%d, %llu)", st.converter,
              (unsigned long long)st.writes);
        CHECK(st.prio_status == NVA_PRIO_IGNORED && st.prio_errno == 0 && !strcmp(nvaudio_prio_text(st.prio_status), "ignored on this system"),
              "thread_prio 18 on the host: recorded as ignored, the writer runs (%d)", st.prio_status);
        sink_close(s);
    }
    nc.thread_prio = 0;
    nc.connection = "TEL2";
    s = sink_nvaudio_open(&nc, err, sizeof err);
    CHECK(s && sink_write(s, pcm, 320, 16000, 1, 0) == 0 && sink_nvaudio_wait_idle(s, 2000) == 0, "TEL2 16 kHz into 32-bit");
    if (s)
        sink_close(s);
    unsetenv("FAKE_NVA_FMT_TEL2");
    t = log_text(P("nva.log"));
    CHECK(!strcmp(t, "open ANN3\ninfo ANN3\nwrite ANN3 1024\nwrite ANN3 1024\nclose ANN3\n"
                     "open TEL2\ninfo TEL2\nwrite TEL2 640\nwrite TEL2 640\nclose TEL2\n"),
          "no converter call when only channels / width differ; fragment sizes of the connection (%s)", t);
    free(t);

    /* V5-4 (visit 4: MPL5 refused every second, music silent): a connection wider than stereo (TDM) at the stream's rate gets our
       stereo spread over its channels (k -> stream channel k mod 2), in its sample width (16, packed 24, 32 bit); an unusable
       format is refused with its numbers in the stats and one log line */
    {
        static const struct { const char *fmt; unsigned ch, size; } wide[] = {
            {"48000/8/4/256/8", 8, 4}, {"48000/6/3/256/8", 6, 3}, {"48000/4/2/256/8", 4, 2}};
        for (i = 0; i < 2048; i++) { pcm[2 * i] = 1000; pcm[2 * i + 1] = -2000; }
        for (size_t w = 0; w < sizeof wide / sizeof wide[0]; w++) {
            char line[64], want[256];
            size_t m = 0;
            remove(P("nva.log"));
            setenv("FAKE_NVA_FMT_MPL5", wide[w].fmt, 1);
            setenv("FAKE_NVA_HEAD", "1", 1);
            nc.connection = "MPL5";
            nc.format = NVA_FMT_WIDE;
            s = sink_nvaudio_open(&nc, err, sizeof err);
            CHECK(s && sink_write(s, pcm, 512, 48000, 2, 0) == 0 && sink_nvaudio_wait_idle(s, 2000) == 0, "MPL5 %s: written", wide[w].fmt);
            if (s) {
                sink_nvaudio_get_stats(s, &st);
                CHECK(st.opens == 1 && st.open_errors == 0 && st.writes == 2 && st.converter == 2 && st.spread == 1 &&
                          st.native_channels == wide[w].ch && st.native_sample_size == wide[w].size,
                      "MPL5 %s: opened, 2 fragments, spread (opens %llu errors %llu writes %llu conv %d spread %d ch %u)", wide[w].fmt,
                      (unsigned long long)st.opens, (unsigned long long)st.open_errors, (unsigned long long)st.writes, st.converter,
                      st.spread, st.native_channels);
                sink_close(s);
            }
            unsetenv("FAKE_NVA_HEAD");
            t = log_text(P("nva.log"));
            snprintf(line, sizeof line, "write MPL5 %u\n", 256u * wide[w].ch * wide[w].size);
            m = (size_t)snprintf(want, sizeof want, "head MPL5");
            for (unsigned k = 0; k < wide[w].ch; k++) {
                long v = k % 2 ? -2000 : 1000;
                v = wide[w].size == 2 ? v : wide[w].size == 3 ? v * 256 : v * 65536;
                m += (size_t)snprintf(want + m, sizeof want - m, " %ld", v);
            }
            CHECK(t && strstr(t, line) && !strstr(t, "BADSIZE") && strstr(t, want), "MPL5 %s: fragment %s, first frame %s (%s)",
                  wide[w].fmt, line, want, t ? t : "");
            {   /* visit 5: the metadata describes what the fragments carry, not 16-bit stereo */
                static const unsigned mk[9] = {0, 0x20, 0xc0, 0xe0, 0xcc, 0xec, 0xfc, 0xef, 0xff};
                snprintf(want, sizeof want, "meta MPL5 mask=0x%x codec=1 bits=%u rate=48000 bitrate=%u\n", mk[wide[w].ch],
                         wide[w].size * 8, wide[w].ch * wide[w].size * 8 * 48000);
                CHECK(t && strstr(t, want), "MPL5 %s wide: metadata %s(%s)", wide[w].fmt, want, t ? t : "");
            }
            free(t);
        }
        /* visit 5 (MPL5 48 kHz 8 ch 4 B: our spread + widening played as static noise). Default (auto = lib): the library's
           converter also at the same rate, 16-bit stereo in, metadata of the stream */
        setenv("FAKE_NVA_FMT_MPL5", "48000/8/4/256/8", 1);
        nc.connection = "MPL5";
        nc.format = NVA_FMT_AUTO;
        remove(P("nva.log"));
        s = sink_nvaudio_open(&nc, err, sizeof err);
        CHECK(s && sink_write(s, pcm, 512, 48000, 2, 0) == 0 && sink_nvaudio_wait_idle(s, 2000) == 0, "MPL5 8/4 auto: written");
        if (s) {
            sink_nvaudio_get_stats(s, &st);
            CHECK(st.converter == 1 && st.format == NVA_FMT_LIB && st.spread == 0 && st.asad == 1 && st.writes == 2 &&
                      st.fragment_frames == 256,
                  "MPL5 8/4 auto: the library's converter, no spread, 2 fragments of 256 frames (conv %d fmt %d spread %d writes %llu)",
                  st.converter, st.format, st.spread, (unsigned long long)st.writes);
            sink_close(s);
        }
        t = log_text(P("nva.log"));
        CHECK(t && !strcmp(t, "open MPL5\ninfo MPL5\nsrc MPL5 48000 2 2\ninfo MPL5\n"
                              "meta MPL5 mask=0xc0 codec=1 bits=16 rate=48000 bitrate=1536000\n"
                              "write MPL5 1024\nwrite MPL5 1024\nclose MPL5\n"),
              "MPL5 8/4 auto: set_pcm_info(48000, 2 B, 2 ch), stereo metadata, fragments of 256 stereo 16-bit frames (%s)", t ? t : "");
        free(t);
        /* source: the stream's samples unconverted, fragments of the connection's byte size (8192 B = 2048 stereo frames) */
        nc.format = NVA_FMT_SOURCE;
        remove(P("nva.log"));
        setenv("FAKE_NVA_HEAD", "1", 1);
        s = sink_nvaudio_open(&nc, err, sizeof err);
        CHECK(s && sink_write(s, pcm, 2048, 48000, 2, 0) == 0 && sink_write(s, pcm, 2048, 48000, 2, 0) == 0 &&
                  sink_nvaudio_wait_idle(s, 2000) == 0, "MPL5 8/4 source: written");
        if (s) {
            sink_nvaudio_get_stats(s, &st);
            CHECK(st.converter == 0 && st.format == NVA_FMT_SOURCE && st.spread == 0 && st.writes == 2 && st.fragment_frames == 2048,
                  "MPL5 8/4 source: no conversion, 2 fragments of 2048 stereo frames (conv %d fmt %d writes %llu frames %u)",
                  st.converter, st.format, (unsigned long long)st.writes, st.fragment_frames);
            sink_close(s);
        }
        unsetenv("FAKE_NVA_HEAD");
        t = log_text(P("nva.log"));
        CHECK(t && strstr(t, "meta MPL5 mask=0xc0 codec=1 bits=16 rate=48000 bitrate=1536000\n") && strstr(t, "write MPL5 8192\n") &&
                  !strstr(t, "src MPL5") && strstr(t, "head MPL5 -131071000 -131071000 -131071000 -131071000 -131071000 -131071000 -131071000 -131071000\n"),
              "MPL5 8/4 source: stereo metadata, 8192-byte fragments of the stream's own samples (the fake reads 4-byte slots: "
              "1000 and -2000 packed) (%s)", t ? t : "");
        free(t);
        /* wide24: 24-bit right-justified in the 4-byte slot, metadata 24 bit */
        nc.format = NVA_FMT_WIDE24;
        remove(P("nva.log"));
        setenv("FAKE_NVA_HEAD", "1", 1);
        s = sink_nvaudio_open(&nc, err, sizeof err);
        CHECK(s && sink_write(s, pcm, 512, 48000, 2, 0) == 0 && sink_nvaudio_wait_idle(s, 2000) == 0, "MPL5 8/4 wide24: written");
        if (s) {
            sink_nvaudio_get_stats(s, &st);
            CHECK(st.format == NVA_FMT_WIDE24 && st.spread == 1 && st.converter == 2, "MPL5 8/4 wide24: own spread (fmt %d)", st.format);
            sink_close(s);
        }
        unsetenv("FAKE_NVA_HEAD");
        t = log_text(P("nva.log"));
        CHECK(t && strstr(t, "meta MPL5 mask=0xff codec=1 bits=24 rate=48000 bitrate=9216000\n") && strstr(t, "write MPL5 8192\n") &&
                  strstr(t, "head MPL5 256000 -512000 256000 -512000 256000 -512000 256000 -512000\n"),
              "MPL5 8/4 wide24: samples x 256, 24-bit metadata (%s)", t ? t : "");
        free(t);
        /* lib refused by the library (status 7: more channels than the connection) falls back to our own conversion */
        setenv("FAKE_NVA_FMT_MPL5", "48000/1/2/256/8", 1);
        nc.format = NVA_FMT_LIB;
        remove(P("nva.log"));
        s = sink_nvaudio_open(&nc, err, sizeof err);
        CHECK(s && sink_write(s, pcm, 512, 48000, 2, 0) == 0 && sink_nvaudio_wait_idle(s, 2000) == 0, "MPL5 mono, lib: written");
        if (s) {
            sink_nvaudio_get_stats(s, &st);
            CHECK(st.converter == 2 && st.format == NVA_FMT_WIDE && st.writes == 2, "MPL5 mono, lib: stereo into mono by our "
                  "resampler (conv %d fmt %d writes %llu)", st.converter, st.format, (unsigned long long)st.writes);
            sink_close(s);
        }
        nc.format = NVA_FMT_AUTO;
        setenv("FAKE_NVA_FMT_MPL5", "48000/17/2/256/8", 1);
        s = sink_nvaudio_open(&nc, err, sizeof err);
        CHECK(s && sink_write(s, pcm, 512, 48000, 2, 0) == 0, "MPL5 17 ch: write queued");
        if (s) {
            sink_nvaudio_wait_idle(s, 2000);
            sink_nvaudio_get_stats(s, &st);
            CHECK(st.opens == 0 && st.open_errors >= 1 && st.native_channels == 17, "MPL5 17 ch: refused, format in the stats (%llu, %u)",
                  (unsigned long long)st.open_errors, st.native_channels);
            sink_close(s);
        }
        unsetenv("FAKE_NVA_FMT_MPL5");
        for (i = 0; i < 2048 * 2; i++)
            pcm[i] = (int16_t)(i * 7);
    }

    /* inactive connection (no route yet): status 4, fragments dropped at the library's pace, write() never blocks */
    setenv("FAKE_NVA_WRITE", "4", 1);
    nc.connection = "ANN4";
    s = sink_nvaudio_open(&nc, err, sizeof err);
    CHECK(s && sink_write(s, pcm, 512, 48000, 2, 0) == 0 && sink_nvaudio_wait_idle(s, 2000) == 0, "inactive: queued and passed on");
    if (s) {
        sink_nvaudio_get_stats(s, &st);
        CHECK(st.inactive == 2 && st.writes == 0 && st.last_status == 4, "inactive counted (%llu)", (unsigned long long)st.inactive);
        sink_close(s);
    }
    unsetenv("FAKE_NVA_WRITE");

    /* microphone: MIC2's own format (fake 16 kHz mono, 320-frame fragments), a reader thread, silence when nothing is there */
    remove(P("nva.log"));
    src = source_nvaudio_open(lib, "MIC2", 18, err, sizeof err);
    CHECK(src && src->rate == 16000 && src->channels == 1, "microphone source MIC2 16 kHz mono (%s)", src ? "" : err);
    if (src) {
        nva_sleep_ms(120);
        r = src->read(src, pcm, 320);
        CHECK(r == 320 && pcm[0] != pcm[8], "read 320 frames of the stand-in tone");
        source_nvaudio_get_stats(src, &ss);
        CHECK(ss.reads >= 2 && ss.errors == 0, "reader thread read whole fragments (%llu)", (unsigned long long)ss.reads);
        CHECK(ss.prio_status == NVA_PRIO_IGNORED, "reader thread_prio 18 on the host: recorded as ignored (%d)", ss.prio_status);
        src->close(src);
    }
    t = log_text(P("nva.log"));
    CHECK(!strncmp(t, "open MIC2\ninfo MIC2\nread MIC2 640\n", 34) && strlen(t) > 12 && !strcmp(t + strlen(t) - 11, "close MIC2\n") &&
              !strstr(t, "BADSIZE") && !strstr(t, "NOWAIT") && !strstr(t, "WRONGDIR"),
          "capture: open, info, fragment reads with a timeout, close (%s)", t);
    free(t);
    src = source_nvaudio_open(lib, "MPL5", 0, err, sizeof err);
    CHECK(src == NULL && strstr(err, "capture"), "a playback connection is no microphone (%s)", err);

    t = log_text(P("nva.log"));
    CHECK(!strstr(t, "BADSIZE") && !strstr(t, "NOWAIT") && !strstr(t, "NOMETA") && !strstr(t, "REFUSED"), "no size, timeout or "
                                                                                                                "name faults");
    free(t);
    setenv("FAKE_NVA_FAIL", "open", 1);
    nc.connection = "MPL5";
    s = sink_nvaudio_open(&nc, err, sizeof err);
    CHECK(s && sink_write(s, pcm, 10, 48000, 2, 0) == 0 && sink_nvaudio_wait_idle(s, 2000) == 0, "failing open: first block queued");
    if (s) {
        sink_nvaudio_get_stats(s, &st);
        CHECK(st.open_errors == 1 && st.dropped == 10 && sink_write(s, pcm, 10, 48000, 2, 0) == -1, "failing open: counted, "
                                                                                                    "later writes refused");
        sink_close(s);
    }
    CHECK(source_nvaudio_open(lib, "MIC2", 0, err, sizeof err) == NULL, "failing capture open: no source");
    unsetenv("FAKE_NVA_FAIL");
    nc.lib = "/nonexistent/libnvaudio.so";
    CHECK(sink_nvaudio_open(&nc, err, sizeof err) == NULL && strstr(err, "not loaded"), "missing library: refused (%s)", err);
}

/* ---------------- HID descriptors and reports ---------------- */
typedef struct {
    unsigned page, usage, bit, size, count;
    long lmin, lmax;
    int array;
    unsigned nus, usages[24], upages[24];
} hfield;

static long sext(uint32_t v, unsigned sz) { return sz == 1 ? (long)(int8_t)v : sz == 2 ? (long)(int16_t)v : (long)(int32_t)v; }

/* a small report-descriptor parser: the bit layout of the input report */
static int hid_layout(const uint8_t *d, size_t n, hfield *f, int max)
{
    unsigned page = 0, size = 0, count = 0, bit = 0, nus = 0, us[32], ups[32], i, c;
    long lmin = 0, lmax = 0;
    int nf = 0;
    size_t p = 0;
    while (p < n) {
        unsigned sz = d[p] & 3u, tag = d[p] & 0xfcu;
        uint32_t v = 0;
        if (sz == 3)
            sz = 4;
        for (i = 0; i < sz; i++)
            v |= (uint32_t)d[p + 1 + i] << (8 * i);
        switch (tag) {
        case 0x04: page = v; break;
        case 0x14: lmin = sext(v, sz); break;
        case 0x24: lmax = sext(v, sz); break;
        case 0x74: size = v; break;
        case 0x94: count = v; break;
        case 0x08:
            if (nus < 32) {
                us[nus] = v;
                ups[nus++] = page;
            }
            break;
        case 0xa0: nus = 0; break;
        case 0x80:
            if (v & 1) {
                bit += size * count;
            } else if (v & 2) {
                for (c = 0; c < count && nf < max; c++) {
                    unsigned k = nus ? (c < nus ? c : nus - 1) : 0;
                    memset(&f[nf], 0, sizeof f[nf]);
                    f[nf].page = nus ? ups[k] : page;
                    f[nf].usage = nus ? us[k] : 0;
                    f[nf].bit = bit;
                    f[nf].size = size;
                    f[nf].lmin = lmin;
                    f[nf].lmax = lmax;
                    nf++;
                    bit += size;
                }
            } else if (nf < max) {
                memset(&f[nf], 0, sizeof f[nf]);
                f[nf].array = 1;
                f[nf].bit = bit;
                f[nf].size = size;
                f[nf].count = count;
                f[nf].lmin = lmin;
                f[nf].lmax = lmax;
                f[nf].nus = nus > 24 ? 24 : nus;
                memcpy(f[nf].usages, us, f[nf].nus * sizeof us[0]);
                memcpy(f[nf].upages, ups, f[nf].nus * sizeof ups[0]);
                nf++;
                bit += size * count;
            }
            nus = 0;
            break;
        default: break;
        }
        p += 1 + sz;
    }
    return nf;
}

static long field_value(const uint8_t *r, const hfield *f)
{
    uint32_t v = 0;
    unsigned i;
    for (i = 0; i < f->size; i++)
        v |= (uint32_t)((r[(f->bit + i) / 8] >> ((f->bit + i) % 8)) & 1u) << i;
    return f->lmin < 0 ? sext(v << (32 - f->size) >> (32 - f->size), f->size <= 8 ? 1 : f->size <= 16 ? 2 : 4) : (long)v;
}

static const hfield *find(const hfield *f, int n, unsigned page, unsigned usage, int nth)
{
    int i;
    for (i = 0; i < n; i++)
        if (!f[i].array && f[i].page == page && f[i].usage == usage && nth-- == 0)
            return &f[i];
    return NULL;
}

static hfield g_touch[16], g_knob[16], g_media[2], g_tel[2];
static int g_nt, g_nk, g_nm, g_ntl;
static unsigned g_tbits;

/* Issue #11 tester 2026-12-16: music paused, a WhatsApp voice message recorded and played (stream 100 "default" -> MPL5 too,
   with the microphone), music resumed: silent. Our side of it with the stand-in library: two sinks on MPL5 at once, the
   microphone beside them, the connection inactive for a while (no route), then routed again. The music sink must neither need a
   reopen nor be touched by the other sink's close, and must play again by itself once the route is back. */
static void voice_message_audio_tests(void)
{
    char lib[400], err[120];
    struct sink_nvaudio_cfg nc;
    struct sink_nvaudio_stats a, b;
    audio_sink *music, *vm;
    audio_source *mic;
    int16_t pcm[1024 * 2];
    int i;
    uint64_t w0;
    snprintf(lib, sizeof lib, "%s/libnvaudio.so", g_stub);
    remove(P("nva-vm.log"));
    setenv("FAKE_NVA_LOG", P("nva-vm.log"), 1);
    unsetenv("FAKE_NVA_FAIL");
    unsetenv("FAKE_NVA_WRITE");
    for (i = 0; i < 1024 * 2; i++)
        pcm[i] = (int16_t)(i * 5);
    memset(&nc, 0, sizeof nc);
    nc.lib = lib;
    nc.connection = "MPL5";
    music = sink_nvaudio_open(&nc, err, sizeof err);
    CHECK(music && sink_write(music, pcm, 1024, 48000, 2, 0) == 0 && sink_nvaudio_wait_idle(music, 2000) == 0, "vm: music (102) plays on MPL5");
    if (!music)
        return;
    /* the route is gone (inactive) while the voice message stream opens a second MPL5 sink and the microphone */
    setenv("FAKE_NVA_WRITE", "4", 1);
    vm = sink_nvaudio_open(&nc, err, sizeof err);
    mic = source_nvaudio_open(lib, "MIC2", 0, err, sizeof err);
    CHECK(vm && mic, "vm: a second MPL5 sink (100 default) and the microphone open beside the music sink");
    if (vm) {
        CHECK(sink_write(vm, pcm, 1024, 48000, 2, 0) == 0 && sink_nvaudio_wait_idle(vm, 3000) == 0, "vm: voice message written while inactive");
        sink_nvaudio_get_stats(vm, &b);
        CHECK(b.inactive > 0 && b.errors == 0, "vm: inactive fragments dropped, not errors (%llu)", (unsigned long long)b.inactive);
    }
    CHECK(sink_write(music, pcm, 1024, 48000, 2, 0) == 0 && sink_nvaudio_wait_idle(music, 3000) == 0, "vm: music written while inactive");
    /* the route comes back */
    unsetenv("FAKE_NVA_WRITE");
    if (vm) {
        sink_nvaudio_get_stats(vm, &b);
        w0 = b.writes;
        CHECK(sink_write(vm, pcm, 1024, 48000, 2, 0) == 0 && sink_nvaudio_wait_idle(vm, 2000) == 0, "vm: voice message after the route is back");
        sink_nvaudio_get_stats(vm, &b);
        CHECK(b.writes == w0 + 4 && b.opens == 1, "vm: the voice message plays again without a reopen (%llu)", (unsigned long long)(b.writes - w0));
        sink_close(vm);
    }
    if (mic)
        mic->close(mic);
    sink_nvaudio_get_stats(music, &a);
    w0 = a.writes;
    CHECK(sink_write(music, pcm, 1024, 48000, 2, 0) == 0 && sink_write(music, pcm, 1024, 48000, 2, 0) == 0 &&
              sink_nvaudio_wait_idle(music, 2000) == 0, "vm: music resumed after the voice message stream closed");
    sink_nvaudio_get_stats(music, &a);
    CHECK(a.writes == w0 + 8 && a.opens == 1 && a.errors == 0 && a.inactive > 0,
          "vm: the music sink plays again by itself, one open, no errors, the other sink's close did not touch it (%llu writes, %llu opens)",
          (unsigned long long)(a.writes - w0), (unsigned long long)a.opens);
    sink_close(music);
    unsetenv("FAKE_NVA_LOG");
}

static void hid_tests(void)
{
    uint8_t desc[256], r[HID_TOUCH_REPORT], k[HID_KNOB_REPORT];
    size_t dl = info_touch_descriptor(800, 480, desc, sizeof desc);
    const hfield *x, *y, *tip, *id1, *x1;
    hid_contact c[2] = {{100, 51, 1}, {300, 2, 1}};
    hid_knob kn;
    g_nt = hid_layout(desc, dl, g_touch, 16);
    x = find(g_touch, g_nt, 1, 0x30, 0);
    y = find(g_touch, g_nt, 1, 0x31, 0);
    tip = find(g_touch, g_nt, 0x0d, 0x33, 0);
    id1 = find(g_touch, g_nt, 0x0d, 0x38, 1);
    x1 = find(g_touch, g_nt, 1, 0x30, 1);
    g_tbits = g_nt ? g_touch[g_nt - 1].bit + g_touch[g_nt - 1].size : 0;
    CHECK(x && y && tip && id1 && x1 && x->lmax == 800 && y->lmax == 480 && g_tbits == HID_TOUCH_REPORT * 8,
          "touch descriptor layout: 2 contacts, X max 800, Y max 480, %u bits", g_tbits);
    hid_touch_report(c, 1, r);
    CHECK(!memcmp(r, "\x00\x01\x64\x00\x33\x00\x01\x00\x00\x00\x00\x00", 12), "touch report = LIVI's vector for (100, 51) down");
    CHECK(x && field_value(r, x) == 100 && field_value(r, y) == 51 && field_value(r, tip) == 1 && field_value(r, id1) == 1,
          "touch report decoded with the descriptor: x 100, y 51, tip 1, second slot id 1");
    c[0].x = -3;
    c[0].y = 70000;
    c[0].down = 0;
    hid_touch_report(c, 2, r);
    CHECK(!memcmp(r, "\x00\x00\x00\x00\xff\xff\x01\x01\x2c\x01\x02\x00", 12), "two contacts, clamping (LIVI vector)");
    g_nk = hid_layout(INFO_KNOB_DESCRIPTOR, sizeof INFO_KNOB_DESCRIPTOR, g_knob, 16);
    memset(&kn, 0, sizeof kn);
    kn.home = kn.back = 1;
    kn.x = -300;
    kn.y = 5;
    kn.wheel = 1;
    hid_knob_report(&kn, k);
    CHECK(!memcmp(k, "\x06\x81\x05\x01", 4), "knob report = LIVI's vector");
    {
        const hfield *sel = find(g_knob, g_nk, 9, 1, 0), *home = find(g_knob, g_nk, 0x0c, 0x223, 0), *back = find(g_knob, g_nk, 0x0c, 0x224, 0),
                     *kx = find(g_knob, g_nk, 1, 0x30, 0), *wh = find(g_knob, g_nk, 1, 0x38, 0);
        CHECK(sel && home && back && kx && wh && field_value(k, sel) == 0 && field_value(k, home) == 1 && field_value(k, back) == 1 &&
                  field_value(k, kx) == -127 && field_value(k, wh) == 1,
              "knob decoded: select 0, AC Home 1, AC Back 1, X -127, wheel +1");
    }
    g_nm = hid_layout(INFO_MEDIA_DESCRIPTOR, sizeof INFO_MEDIA_DESCRIPTOR, g_media, 2);
    g_ntl = hid_layout(INFO_TELEPHONY_DESCRIPTOR, sizeof INFO_TELEPHONY_DESCRIPTOR, g_tel, 2);
    CHECK(g_nm == 1 && g_media[0].array && g_media[0].usages[HID_MEDIA_PLAY_PAUSE] == 0xcd && g_media[0].usages[HID_MEDIA_NEXT] == 0xb5 &&
              g_media[0].usages[HID_MEDIA_PREV] == 0xb6 && g_media[0].usages[HID_MEDIA_PLAY] == 0xb0,
          "media indexes map to play/pause 0xcd, next 0xb5, previous 0xb6, play 0xb0");
    CHECK(g_ntl == 1 && g_tel[0].nus == 18 && g_tel[0].usages[HID_TEL_HOOK] == 0x20 && g_tel[0].usages[HID_TEL_DROP] == 0x26 &&
              g_tel[0].usages[HID_TEL_MUTE] == 0x2f && g_tel[0].usages[HID_TEL_DELETE] == 0x2a && g_tel[0].upages[HID_TEL_DELETE] == 7,
          "telephony indexes: hook 0x20, drop 0x26, mute 0x2f, delete = keyboard 0x2a");
}

/* ---------------- the command port to the event channel ---------------- */
typedef struct {
    int fd;
    frame_dir rd, wr;
    uint8_t in[16384], plain[16384];
    size_t ilen, plen;
} fake_phone;

static ap_session g_ss;
static ap_session *active_ss(void *ctx)
{
    (void)ctx;
    return &g_ss;
}

static void pump(ap_events *e, int ms)
{
    ap_pollset ps;
    uint64_t end = ap_now_ns() + (uint64_t)ms * 1000000u;
    while (ap_now_ns() < end) {
        int k, r;
        pollset_reset(&ps);
        events_add_poll(e, &ps);
        r = poll(ps.pfd, (nfds_t)ps.n, 5);
        for (k = 0; r > 0 && k < ps.n; k++)
            if (ps.pfd[k].revents)
                ps.fn[k](ps.obj[k], ps.pfd[k].fd, ps.pfd[k].revents, ap_now_ns());
    }
}

static uint8_t g_body[8192];
static int phone_read(fake_phone *p, ap_events *e, bp_doc *d)
{
    uint64_t end = ap_now_ns() + 800000000ull;
    while (ap_now_ns() < end) {
        rtsp_msg m;
        ssize_t n;
        size_t used, pl;
        while (frame_open(&p->rd, p->in, p->ilen, p->plain + p->plen, sizeof p->plain - p->plen, &used, &pl) == FRAME_OK) {
            memmove(p->in, p->in + used, p->ilen - used);
            p->ilen -= used;
            p->plen += pl;
        }
        if (rtsp_parse(p->plain, p->plen, 8192, &m) == RTSP_OK) {
            size_t bl = m.blen;
            int ok = rtsp_method_is(&m, "POST") && rtsp_path_ends(&m, "/command");
            memcpy(g_body, m.body, bl);
            memmove(p->plain, p->plain + m.total, p->plen - m.total);
            p->plen -= m.total;
            return ok && bp_open(d, g_body, bl, NULL) == BP_OK ? 0 : -1;
        }
        n = recv(p->fd, p->in + p->ilen, sizeof p->in - p->ilen, MSG_DONTWAIT);
        if (n > 0)
            p->ilen += (size_t)n;
        else
            pump(e, 2);
    }
    return -1;
}

/* the next event must be hidSendReport for uid; returns the report length (report copied to rep) or -1 */
static int next_hid(fake_phone *ph, ap_events *e, const char *uid, uint8_t *rep)
{
    bp_doc d;
    char s[48];
    const uint8_t *p;
    size_t n;
    if (phone_read(ph, e, &d) || bp_get_str(&d, bp_root(&d), "type", s, sizeof s) <= 0 || strcmp(s, "hidSendReport") ||
        bp_get_str(&d, bp_root(&d), "uuid", s, sizeof s) <= 0 || strcmp(s, uid) ||
        bp_data(&d, bp_dict_get(&d, bp_root(&d), "hidReport"), &p, &n) != BP_OK || n > 64)
        return -1;
    memcpy(rep, p, n);
    return (int)n;
}

static int next_type(fake_phone *ph, ap_events *e, const char *type, bp_doc *d)
{
    char s[48];
    return phone_read(ph, e, d) == 0 && bp_get_str(d, bp_root(d), "type", s, sizeof s) > 0 && !strcmp(s, type) ? 0 : -1;
}

/* the next event must be this ui/mapAppearanceUpdate for uuid with appearanceMode mode and appearanceSetting 1 (as /info) */
static int appearance_next(fake_phone *ph, ap_events *e, const char *type, const char *uuid, uint64_t mode)
{
    bp_doc d;
    bp_obj p;
    char s[48];
    uint64_t m = 9, st = 9;
    if (next_type(ph, e, type, &d))
        return -1;
    p = bp_dict_get(&d, bp_root(&d), "params");
    if (bp_get_str(&d, p, "uuid", s, sizeof s) <= 0 || strcmp(s, uuid) || bp_get_uint(&d, p, "appearanceMode", &m) ||
        bp_get_uint(&d, p, "appearanceSetting", &st))
        return -1;
    return m == mode && st == INFO_APPEARANCE_SETTING ? 0 : -1;
}

static int g_fa_calls, g_f1_calls;
static const char *fa_hook(void *ctx) { (void)ctx; g_fa_calls++; return "ok"; }
static const char *f1_hook(void *ctx, const char *peer) { (void)ctx; (void)peer; g_f1_calls++; return "ok"; }

static void ctl_tests(void)
{
    static ap_conf c;
    static ap_media m;
    static ap_ctl t;
    fake_phone ph;
    pair_channel_keys k;
    struct sockaddr_in sa;
    uint8_t shared[32], rep[64];
    char cmd[128], reply[256], err[120];
    bp_doc d;
    uint64_t v;
    int i, n;
    const hfield *x = find(g_touch, g_nt, 1, 0x30, 0), *y = find(g_touch, g_nt, 1, 0x31, 0), *tip = find(g_touch, g_nt, 0x0d, 0x33, 0),
                 *wh = find(g_knob, g_nk, 1, 0x38, 0), *sel = find(g_knob, g_nk, 9, 1, 0), *home = find(g_knob, g_nk, 0x0c, 0x223, 0);
    const char *ans;
#define RUN(s) (snprintf(cmd, sizeof cmd, "%s", s), ctl_exec(&t, cmd, reply, sizeof reply))
    ap_conf_defaults(&c);
    c.alt.enable = 1;
    strcpy(c.video_backend, "none");
    strcpy(c.audio_sink, "none");
    c.cluster_enable = 0;
    snprintf(c.hmi_session_path, sizeof c.hmi_session_path, "%s/ctlhmi/session", g_dir);
    snprintf(c.hmi_request_path, sizeof c.hmi_request_path, "%s/ctlhmi/request", g_dir);
    CHECK(media_init(&m, &c, err, sizeof err) == 0, "media_init without backends (%s)", err);
    memset(&t, 0, sizeof t);
    t.c = &c;
    t.m = &m;
    t.active = NULL;
    CHECK(!strcmp(RUN("touch down 1 1"), "err no session"), "no session: refused");
    ans = RUN("status");
    CHECK(!strncmp(ans, "session=none screen=? audio=?", 29) && strstr(ans, "video=off cluster=off audio=none mic=off"), "status line (%s)", ans);
    CHECK(strstr(ans, " night=?") != NULL, "status: no car day/night yet (%s)", ans);
    CHECK(!strcmp(RUN("night 1"), "ok") && info_car_night() == 1 && strstr(RUN("status"), " night=1") != NULL,
          "night without a session: kept (for /info), ok");
    CHECK(!strncmp(RUN("night 2"), "err usage", 9) && info_car_night() == 1, "night 2 without a session: refused, value kept");
    info_set_car_night(-1);
    t.active = active_ss;
    for (i = 0; i < 32; i++)
        shared[i] = (uint8_t)(i * 5 + 3);
    events_init(&g_ss.ev);
    CHECK(events_open(&g_ss.ev, "127.0.0.1", 0, 0x7f000001u, shared) == 0, "event listener");
    memset(&ph, 0, sizeof ph);
    ph.fd = socket(AF_INET, SOCK_STREAM, 0);
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(g_ss.ev.port);
    sa.sin_addr.s_addr = htonl(0x7f000001u);
    CHECK(connect(ph.fd, (struct sockaddr *)&sa, sizeof sa) == 0, "phone connects");
    pair_derive_events_keys(shared, 32, &k);
    frame_dir_init(&ph.rd, k.write_key);
    frame_dir_init(&ph.wr, k.read_key);
    pump(&g_ss.ev, 30);

    /* touch: down, move, up -> three reports; decoded with the descriptor layout */
    CHECK(!strcmp(RUN("touch down 120 200"), "ok") && !strcmp(RUN("WC touch move 130 210"), "ok") && !strcmp(RUN("touch up"), "ok"),
          "touch down/move/up accepted");
    n = next_hid(&ph, &g_ss.ev, "2a2a2a2a", rep);
    CHECK(n == 12 && x && field_value(rep, x) == 120 && field_value(rep, y) == 200 && field_value(rep, tip) == 1, "touch down (120, 200) tip 1");
    n = next_hid(&ph, &g_ss.ev, "2a2a2a2a", rep);
    CHECK(n == 12 && field_value(rep, x) == 130 && field_value(rep, y) == 210 && field_value(rep, tip) == 1, "touch move (130, 210)");
    n = next_hid(&ph, &g_ss.ev, "2a2a2a2a", rep);
    CHECK(n == 12 && field_value(rep, x) == 130 && field_value(rep, y) == 210 && field_value(rep, tip) == 0, "touch up: tip 0 at the last place");
    CHECK(!strcmp(RUN("touch move 1 1"), "err touch not down") && !strcmp(RUN("touch down 5000 -4"), "ok"), "move without down refused; clamp");
    n = next_hid(&ph, &g_ss.ev, "2a2a2a2a", rep);
    CHECK(n == 12 && field_value(rep, x) == 1264 && field_value(rep, y) == 0, "coordinates clamped to the display (1264, 0)");
    RUN("touch up");
    next_hid(&ph, &g_ss.ev, "2a2a2a2a", rep);
    /* knob */
    CHECK(!strcmp(RUN("knob rotate -3"), "ok") && !strcmp(RUN("knob press"), "ok"), "knob rotate and press");
    n = next_hid(&ph, &g_ss.ev, "2a2a2a2b", rep);
    CHECK(n == 4 && wh && field_value(rep, wh) == -3, "knob wheel -3");
    n = next_hid(&ph, &g_ss.ev, "2a2a2a2b", rep);
    CHECK(n == 4 && field_value(rep, wh) == 0 && rep[0] == 0, "wheel back to 0");
    n = next_hid(&ph, &g_ss.ev, "2a2a2a2b", rep);
    CHECK(n == 4 && sel && field_value(rep, sel) == 1, "knob select down");
    n = next_hid(&ph, &g_ss.ev, "2a2a2a2b", rep);
    CHECK(n == 4 && field_value(rep, sel) == 0, "knob select up");
    /* buttons */
    {
        static const struct {
            const char *cmd, *uid;
            unsigned usage;
        } BT[] = {{"button playpause", "2a2a2a2c", 0xcd}, {"button next", "2a2a2a2c", 0xb5}, {"button prev", "2a2a2a2c", 0xb6},
                  {"button hook", "2a2a2a2d", 0x20},      {"button drop", "2a2a2a2d", 0x26}};
        size_t j;
        for (j = 0; j < sizeof BT / sizeof BT[0]; j++) {
            const hfield *a = BT[j].uid[7] == 'c' ? &g_media[0] : &g_tel[0];
            int n1, n2;
            uint8_t r2[64];
            CHECK(!strcmp(RUN(BT[j].cmd), "ok"), "%s accepted", BT[j].cmd);
            n1 = next_hid(&ph, &g_ss.ev, BT[j].uid, rep);
            n2 = next_hid(&ph, &g_ss.ev, BT[j].uid, r2);
            CHECK(n1 == 1 && n2 == 1 && rep[0] < a->nus && a->usages[rep[0]] == BT[j].usage && r2[0] == 0,
                  "%s: usage 0x%x pressed then released", BT[j].cmd, BT[j].usage);
        }
    }
    CHECK(!strcmp(RUN("button home"), "ok"), "home");
    n = next_hid(&ph, &g_ss.ev, "2a2a2a2b", rep);
    CHECK(n == 4 && home && field_value(rep, home) == 1, "home = AC Home on the knob device");
    next_hid(&ph, &g_ss.ev, "2a2a2a2b", rep);
    /* Siri, night mode, UI */
    g_ss.night_sent = 1; /* /info at the start said day */
    CHECK(!strcmp(RUN("button siri"), "ok") && !strcmp(RUN("siri down"), "ok") && !strcmp(RUN("night 1"), "ok") &&
              !strcmp(RUN("ui"), "ok") && !strcmp(RUN("showui maps:"), "ok") && !strcmp(RUN("keyframe alt"), "ok"),
          "siri, night, ui, showui, keyframe accepted");
    CHECK(next_type(&ph, &g_ss.ev, "requestSiri", &d) == 0 &&
              bp_get_uint(&d, bp_dict_get(&d, bp_root(&d), "params"), "siriAction", &v) == 0 && v == 2, "requestSiri 2 (button down)");
    CHECK(next_type(&ph, &g_ss.ev, "requestSiri", &d) == 0 &&
              bp_get_uint(&d, bp_dict_get(&d, bp_root(&d), "params"), "siriAction", &v) == 0 && v == 3, "requestSiri 3 (button up)");
    CHECK(next_type(&ph, &g_ss.ev, "requestSiri", &d) == 0, "siri down alone");
    CHECK(next_type(&ph, &g_ss.ev, "setNightMode", &d) == 0 && bp_get_truthy(&d, bp_dict_get(&d, bp_root(&d), "params"), "nightMode"),
          "setNightMode true");
    /* day -> night: uiAppearanceUpdate + mapAppearanceUpdate for the main and the alt display (alt enabled above) */
    CHECK(appearance_next(&ph, &g_ss.ev, "uiAppearanceUpdate", c.main.uuid, 1) == 0, "night 1: uiAppearanceUpdate main dark");
    CHECK(appearance_next(&ph, &g_ss.ev, "mapAppearanceUpdate", c.main.uuid, 1) == 0, "night 1: mapAppearanceUpdate main dark");
    CHECK(appearance_next(&ph, &g_ss.ev, "uiAppearanceUpdate", c.alt.uuid, 1) == 0, "night 1: uiAppearanceUpdate alt dark");
    CHECK(appearance_next(&ph, &g_ss.ev, "mapAppearanceUpdate", c.alt.uuid, 1) == 0, "night 1: mapAppearanceUpdate alt dark");
    CHECK(g_ss.night_sent == 2, "night 1: the session's day/night is now night");
    CHECK(next_type(&ph, &g_ss.ev, "requestUI", &d) == 0 && bp_dict_get(&d, bp_root(&d), "params") == BP_NIL, "requestUI without url");
    {
        char s[48];
        CHECK(next_type(&ph, &g_ss.ev, "requestUI", &d) == 0 &&
                  bp_get_str(&d, bp_dict_get(&d, bp_root(&d), "params"), "url", s, sizeof s) > 0 && !strcmp(s, "maps:"),
              "showui maps:");
        CHECK(next_type(&ph, &g_ss.ev, "forceKeyFrame", &d) == 0 &&
                  bp_get_str(&d, bp_dict_get(&d, bp_root(&d), "params"), "uuid", s, sizeof s) > 0 && !strcmp(s, c.alt.uuid),
              "keyframe alt: forceKeyFrame with the alt display uuid");
    }
    /* night again with the same value: setNightMode only, no appearance updates (the next command follows it directly) */
    CHECK(!strcmp(RUN("night 1"), "ok") && !strcmp(RUN("ui"), "ok"), "night 1 again, ui");
    CHECK(next_type(&ph, &g_ss.ev, "setNightMode", &d) == 0, "night 1 again: setNightMode");
    CHECK(next_type(&ph, &g_ss.ev, "requestUI", &d) == 0, "night 1 again: no appearance updates (requestUI next)");
    /* without the alt display: night -> day only for the main display */
    c.alt.enable = 0;
    CHECK(!strcmp(RUN("keyframe alt"), "err no second screen"), "keyframe alt without a second screen refused");
    CHECK(!strcmp(RUN("night 0"), "ok") && !strcmp(RUN("ui"), "ok"), "night 0 (no alt display), ui");
    CHECK(next_type(&ph, &g_ss.ev, "setNightMode", &d) == 0 && !bp_get_truthy(&d, bp_dict_get(&d, bp_root(&d), "params"), "nightMode"),
          "night 0: setNightMode false");
    CHECK(appearance_next(&ph, &g_ss.ev, "uiAppearanceUpdate", c.main.uuid, 0) == 0, "night 0: uiAppearanceUpdate main light");
    CHECK(appearance_next(&ph, &g_ss.ev, "mapAppearanceUpdate", c.main.uuid, 0) == 0, "night 0: mapAppearanceUpdate main light");
    CHECK(next_type(&ph, &g_ss.ev, "requestUI", &d) == 0, "night 0 without alt: nothing for the alt display (requestUI next)");
    c.alt.enable = 1;
    /* unknown (no /info on this connection): the first night sends the updates */
    g_ss.night_sent = 0;
    CHECK(!strcmp(RUN("night 0"), "ok"), "night 0 with an unknown session value");
    CHECK(next_type(&ph, &g_ss.ev, "setNightMode", &d) == 0 && appearance_next(&ph, &g_ss.ev, "uiAppearanceUpdate", c.main.uuid, 0) == 0 &&
              appearance_next(&ph, &g_ss.ev, "mapAppearanceUpdate", c.main.uuid, 0) == 0 &&
              appearance_next(&ph, &g_ss.ev, "uiAppearanceUpdate", c.alt.uuid, 0) == 0 &&
              appearance_next(&ph, &g_ss.ev, "mapAppearanceUpdate", c.alt.uuid, 0) == 0 && g_ss.night_sent == 1,
          "unknown session value: setNightMode and the updates for both displays");
    info_set_car_night(-1);
    /* zoom (issue #13): only with a map stream on the alt display; changeMapZoomLevel with the direction and the alt uuid */
    {
        char zs[48];
        int zk;
        CHECK(!strcmp(RUN("zoom in"), "err no map stream") && !strncmp(RUN("zoom up"), "err usage", 9), "zoom: no alt stream / bad word");
        for (zk = 0; zk < AP_MAX_STREAMS && g_ss.st[zk].used; zk++)
            ;
        CHECK(zk < AP_MAX_STREAMS, "zoom: a free stream slot");
        if (zk < AP_MAX_STREAMS) {
            g_ss.st[zk].used = 1;
            g_ss.st[zk].type = AP_ST_ALT_SCREEN;
            CHECK(!strcmp(RUN("zoom in"), "ok") && !strcmp(RUN("zoom out"), "ok"), "zoom in, zoom out accepted");
            CHECK(next_type(&ph, &g_ss.ev, "changeMapZoomLevel", &d) == 0 &&
                      bp_get_uint(&d, bp_dict_get(&d, bp_root(&d), "params"), "zoomDirection", &v) == 0 && v == 0 &&
                      bp_get_str(&d, bp_dict_get(&d, bp_root(&d), "params"), "uuid", zs, sizeof zs) > 0 && !strcmp(zs, c.alt.uuid),
                  "zoom in: changeMapZoomLevel 0 on the alt display");
            CHECK(next_type(&ph, &g_ss.ev, "changeMapZoomLevel", &d) == 0 &&
                      bp_get_uint(&d, bp_dict_get(&d, bp_root(&d), "params"), "zoomDirection", &v) == 0 && v == 1,
                  "zoom out: changeMapZoomLevel 1");
            memset(&g_ss.st[zk], 0, sizeof g_ss.st[zk]);
        }
    }
    /* modes: the optional 4th word is the HMI's transfer priority (user 500, nice 100); without it take 100, borrow 500 */
    {
        static const struct {
            const char *cmd;
            uint64_t type, prio;
        } MO[] = {{"modes screen take user", 1, 500}, {"modes screen take", 1, 100}, {"modes screen borrow nice", 3, 100},
                  {"modes screen borrow", 3, 500},    {"modes audio take user", 1, 500}, {"modes screen unborrow user", 4, 0}};
        size_t j;
        for (j = 0; j < sizeof MO / sizeof MO[0]; j++) {
            bp_obj r0;
            uint64_t tt = 0, pr = 0;
            CHECK(!strcmp(RUN(MO[j].cmd), "ok"), "%s accepted", MO[j].cmd);
            CHECK(next_type(&ph, &g_ss.ev, "changeModes", &d) == 0, "%s: changeModes", MO[j].cmd);
            r0 = bp_array_at(&d, bp_dict_get(&d, bp_dict_get(&d, bp_root(&d), "params"), "resources"), 0);
            if (bp_get_uint(&d, r0, "transferPriority", &pr) != 0)
                pr = 0;
            CHECK(bp_get_uint(&d, r0, "transferType", &tt) == 0 && tt == MO[j].type && pr == MO[j].prio,
                  "%s: transferType %llu priority %llu", MO[j].cmd, (unsigned long long)tt, (unsigned long long)pr);
        }
        CHECK(!strncmp(RUN("modes screen take urgent"), "err usage", 9) && !strncmp(RUN("modes screen take user x"), "err usage", 9),
              "modes: an unknown priority word or a 5th word refused");
    }
    CHECK(!strncmp(RUN("knob rotate 0"), "err", 3) && !strncmp(RUN("knob rotate 300"), "err", 3) && !strncmp(RUN("button eject"), "err", 3) &&
              !strncmp(RUN("night 2"), "err", 3) && !strncmp(RUN("touch down x 1"), "err", 3) && !strncmp(RUN("siri sideways"), "err", 3) &&
              !strncmp(RUN(""), "err", 3) && !strncmp(RUN("bogus"), "err", 3),
          "bad commands refused");
    c.hid_media = 0;
    CHECK(!strcmp(RUN("forget all"), "err forget not available"), "forget all without a hook: refused");
    t.forget = f1_hook;
    t.forget_all = fa_hook;
    g_fa_calls = g_f1_calls = 0;
    CHECK(!strcmp(RUN("forget all"), "ok") && g_fa_calls == 1 && g_f1_calls == 0, "forget all: the answer of the hook, the single-peer hook not called");
    CHECK(!strncmp(RUN("forget ALL"), "err usage", 9) && !strncmp(RUN("forget all x"), "err usage", 9) && !strncmp(RUN("forget"), "err usage", 9) &&
              g_fa_calls == 1 && g_f1_calls == 0, "forget ALL, forget all x, forget: usage error, no hook called");
    CHECK(!strcmp(RUN("forget 00ff"), "ok") && g_f1_calls == 1 && g_fa_calls == 1, "forget PEER still goes to the single-peer hook");
    t.forget = NULL;
    t.forget_all = NULL;
    CHECK(!strncmp(RUN("button next"), "err media device off", 20), "a device that /info does not offer is refused");
    c.hid_media = 1;
    close(ph.fd);
    events_close(&g_ss.ev);
    media_free(&m);
#undef RUN
}

/* ---------------- modes ---------------- */
static void modes_tests(void)
{
    ap_modes mo;
    bp_writer w;
    bpw_node nodes[64];
    char arena[256], t[160];
    uint8_t out[1024];
    uint32_t r, res, st, e;
    long n;
    bp_doc d;
    modes_reset(&mo);
    modes_format(&mo, t, sizeof t);
    CHECK(!strcmp(t, "screen=? audio=? speech=? call=? turns=?"), "unknown at start (%s)", t);
    bpw_init(&w, nodes, 64, arena, sizeof arena);
    r = bpw_dict(&w);
    res = bpw_array(&w);
    e = bpw_dict(&w);
    bpw_put_uint(&w, e, "resourceID", 1);
    bpw_put_uint(&w, e, "entity", 1);
    bpw_add(&w, res, e);
    e = bpw_dict(&w);
    bpw_put_uint(&w, e, "resourceID", 2);
    bpw_put_uint(&w, e, "entity", 2);
    bpw_add(&w, res, e);
    bpw_put(&w, r, "resources", res);
    st = bpw_array(&w);
    e = bpw_dict(&w);
    bpw_put_uint(&w, e, "appStateID", 1);
    bpw_put_int(&w, e, "speechMode", 2);
    bpw_add(&w, st, e);
    e = bpw_dict(&w);
    bpw_put_uint(&w, e, "appStateID", 2);
    bpw_put_uint(&w, e, "entity", 0);
    bpw_add(&w, st, e);
    e = bpw_dict(&w);
    bpw_put_uint(&w, e, "appStateID", 3);
    bpw_put_uint(&w, e, "entity", 1);
    bpw_add(&w, st, e);
    bpw_put(&w, r, "appStates", st);
    n = bpw_serialize(&w, r, out, sizeof out);
    CHECK(n > 0 && bp_open(&d, out, (size_t)n, NULL) == BP_OK && modes_apply(&mo, &d, bp_root(&d)) == 1, "modesChanged applied");
    modes_format(&mo, t, sizeof t);
    CHECK(!strcmp(t, "screen=phone audio=car speech=recognizing call=none turns=phone"), "state (%s)", t);
    CHECK(modes_apply(&mo, &d, bp_root(&d)) == 0 && mo.updates == 1, "the same state again: no change");
    bpw_init(&w, nodes, 64, arena, sizeof arena);
    r = bpw_dict(&w);
    st = bpw_array(&w);
    e = bpw_dict(&w);
    bpw_put_uint(&w, e, "appStateID", 1);
    bpw_put_int(&w, e, "speechMode", -1);
    bpw_add(&w, st, e);
    bpw_put(&w, r, "appStates", st);
    n = bpw_serialize(&w, r, out, sizeof out);
    bp_open(&d, out, (size_t)n, NULL);
    CHECK(modes_apply(&mo, &d, bp_root(&d)) == 1, "speech ended");
    modes_format(&mo, t, sizeof t);
    CHECK(strstr(t, "speech=none") && strstr(t, "screen=phone"), "partial update keeps the rest (%s)", t);
}

/* ---------------- HMI files ---------------- */
static int file_has(const char *path, const char *text)
{
    size_t n;
    uint8_t *b = slurp(path, &n);
    int r;
    if (!b)
        return 0;
    b[n] = 0;
    r = strstr((char *)b, text) != NULL;
    free(b);
    return r;
}

static void put(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    fputs(text, f);
    fclose(f);
}

static void hmi_tests(void)
{
    hmi_ipc h;
    char sp[300], rp[300], dir[300], txt[300];
    struct stat st;
    char bt[18];
    snprintf(dir, sizeof dir, "%s/ramdisk", g_dir);
    snprintf(sp, sizeof sp, "%s/ramdisk/wlcp/hmi/session", g_dir);
    snprintf(rp, sizeof rp, "%s/ramdisk/wlcp/hmi/request", g_dir);
    mkdir(dir, 0755);
    CHECK(hmi_normalize_bt("aa-bb-cc-dd-ee-0f", bt) == 0 && !strcmp(bt, "AA:BB:CC:DD:EE:0F") && hmi_normalize_bt("AA:BB", bt) == -1 &&
              hmi_normalize_bt("AA:BB:CC:DD:EE:FG", bt) == -1,
          "address normalisation");
    hmi_init(&h, sp, rp, 1000);
    CHECK(stat(sp, &st) != 0 && stat(dir, &st) == 0, "directories made, no session file yet");
    hmi_new_id(&h, 12345);
    CHECK(hmi_publish(&h, HMI_OFFERED, "Bob's\niPhone\nstate=up", "aa:bb:cc:dd:ee:ff", "screen=? audio=?", 100) == 0 && h.writes == 1,
          "offered written");
    snprintf(txt, sizeof txt, "v=1\nid=%s\nstate=offered\nname=Bob'siPhonestate=up\nbt=AA:BB:CC:DD:EE:FF\nmodereq=prio\nscreen=?\naudio=?\n", h.id);
    {
        size_t n;
        uint8_t *b = slurp(sp, &n);
        CHECK(b && n == strlen(txt) && !memcmp(b, txt, n), "file content (line breaks in the name removed)");
        free(b);
    }
    CHECK(strlen(h.id) >= 1 && strlen(h.id) <= 32 && strspn(h.id, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-") == strlen(h.id),
          "id is 1..32 of [A-Za-z0-9._-] (%s)", h.id);
    hmi_publish(&h, HMI_OFFERED, "Bob's\niPhone\nstate=up", "aa:bb:cc:dd:ee:ff", "screen=? audio=?", 200);
    hmi_tick(&h, 900);
    CHECK(h.writes == 1, "unchanged: no rewrite before the refresh time");
    hmi_tick(&h, 1100);
    CHECK(h.writes == 2 && hmi_timeout_ms(&h, 1100) == 1000, "heartbeat rewrite after refresh_ms");
    hmi_tick(&h, 1098); /* a round's clock read before the write (media.c publishes with a fresh one) */
    CHECK(h.writes == 2 && hmi_timeout_ms(&h, 1098) == 1002, "a tick older than the last write: no rewrite (no wrap)");
    hmi_publish(&h, HMI_UP, NULL, NULL, NULL, 1200);
    CHECK(h.writes == 3 && file_has(sp, "state=up\n") && file_has(sp, "bt=AA:BB:CC:DD:EE:FF"), "up written at once");
    CHECK(hmi_poll_request(&h) == HMI_REQ_NONE, "no request file");
    snprintf(txt, sizeof txt, "v=1\nhmi=777\nseq=1\nreq=connect\nid=%s\n", h.id);
    put(rp, txt);
    CHECK(hmi_poll_request(&h) == HMI_REQ_CONNECT && hmi_poll_request(&h) == HMI_REQ_NONE, "connect once per (hmi, seq)");
    put(rp, "v=1\nhmi=777\nseq=2\nreq=disconnect\nid=other-session\n");
    CHECK(hmi_poll_request(&h) == HMI_REQ_NONE && h.stale == 1, "another id: stale, ignored");
    snprintf(txt, sizeof txt, "v=2\nhmi=777\nseq=3\nreq=disconnect\nid=%s\n", h.id);
    put(rp, txt);
    CHECK(hmi_poll_request(&h) == HMI_REQ_NONE, "unknown version ignored");
    snprintf(txt, sizeof txt, "v=1\nhmi=778\nseq=1\nreq=disconnect\nid=%s\n", h.id);
    put(rp, txt);
    CHECK(hmi_poll_request(&h) == HMI_REQ_DISCONNECT, "a new HMI start with seq 1 is a new request");
    hmi_clear(&h);
    CHECK(stat(sp, &st) != 0 && h.state == HMI_NONE, "session file removed");
    /* a restart: the request present at start counts as seen, a stale session file is removed */
    put(sp, "v=1\nid=old\nstate=up\nname=x\nbt=AABBCCDDEEFF\n");
    hmi_init(&h, sp, rp, 1000);
    hmi_new_id(&h, 99);
    hmi_publish(&h, HMI_OFFERED, "x", "", NULL, 0);
    CHECK(stat(sp, &st) == 0 && hmi_poll_request(&h) == HMI_REQ_NONE, "old request not acted on after a restart");
    CHECK(file_has(sp, "bt=\n"), "no usable address: bt empty (the HMI ignores such a file)");
    hmi_clear(&h);
}

/* ---------------- audio source exchange with the HMI package (hmi_audio.h) ---------------- */
static int hau_recv(int fd, char *out, size_t cap)
{
    struct pollfd p;
    long n;
    p.fd = fd;
    p.events = POLLIN;
    p.revents = 0;
    if (poll(&p, 1, 1000) != 1)
        return -1;
    n = recv(fd, out, cap - 1, 0);
    if (n < 0)
        return -1;
    out[n] = 0;
    return 0;
}

static int hau_none(int fd)
{
    struct pollfd p;
    p.fd = fd;
    p.events = POLLIN;
    p.revents = 0;
    return poll(&p, 1, 100) == 0;
}

/* a duckAudio / unduckAudio params dict: ms < 0 / vol NOVOL (NAN) = left out (the phone's volume is dB, so negative is a value); vol_int: volume as an integer; buf holds the plist */
#define NOVOL NAN
static int duck_doc(bp_doc *d, uint8_t *buf, size_t cap, double ms, double vol, int ms_real, int vol_int)
{
    bp_writer w;
    bpw_node nodes[8];
    char arena[64];
    uint32_t r;
    long n;
    bpw_init(&w, nodes, 8, arena, sizeof arena);
    r = bpw_dict(&w);
    if (ms >= 0) {
        if (ms_real)
            bpw_put_real(&w, r, "durationMs", ms);
        else
            bpw_put_uint(&w, r, "durationMs", (uint64_t)ms);
    }
    if (vol == vol) {
        if (vol_int)
            bpw_put_uint(&w, r, "volume", (uint64_t)vol);
        else
            bpw_put_real(&w, r, "volume", vol);
    }
    n = bpw_serialize(&w, r, buf, cap);
    return n > 0 && bp_open(d, buf, (size_t)n, NULL) == BP_OK ? 0 : -1;
}

static void duck_tests(int fd, uint16_t port)
{
    hmi_audio a;
    bp_doc d;
    uint8_t buf[256];
    unsigned ms = 0;
    double vol = 0;
    char got[256];
    /* params: volume in dB (iOS -20.0, hypercar -12.0); 0 < v <= 1 linear; > 1 invalid (none) */
    {
        static const struct {
            double in;
            int is_int, how;
            double lo, hi;
            const char *text;
        } V[] = {
            {-20.0, 0, HA_VOL_DB, 0.0999, 0.1001, "-20.0 dB (level 0.100)"},
            {-12.0, 0, HA_VOL_DB, 0.2510, 0.2513, "-12.0 dB (level 0.251)"},
            {0.0, 0, HA_VOL_DB, 1.0, 1.0, "0.0 dB (level 1.000)"},
            {0.0, 1, HA_VOL_DB, 1.0, 1.0, "0.0 dB (level 1.000)"},
            {-144.0, 0, HA_VOL_DB, HA_DUCK_FLOOR, HA_DUCK_FLOOR, "-144.0 dB (level 0.050)"},
            {-INFINITY, 0, HA_VOL_DB, HA_DUCK_FLOOR, HA_DUCK_FLOOR, "-inf dB (level 0.050)"},
            {0.25, 0, HA_VOL_LINEAR, 0.25, 0.25, "0.250 linear (level 0.250)"},
            {0.01, 0, HA_VOL_LINEAR, HA_DUCK_FLOOR, HA_DUCK_FLOOR, "0.010 linear (level 0.050)"},
            {1.0, 1, HA_VOL_LINEAR, 1.0, 1.0, "1.000 linear (level 1.000)"},
            {5.0, 0, HA_VOL_INVALID, -1.0, -1.0, "5.000 invalid (none)"},
            {INFINITY, 0, HA_VOL_INVALID, -1.0, -1.0, "inf invalid (none)"},
        };
        size_t i;
        for (i = 0; i < sizeof V / sizeof V[0]; i++) {
            double raw = 0;
            int how = -1;
            char vt[64];
            CHECK(!duck_doc(&d, buf, sizeof buf, 500, V[i].in, 0, V[i].is_int) &&
                      hmi_audio_duck_params(&d, bp_root(&d), &ms, &vol, &raw, &how) == 1 && ms == 500 && how == V[i].how &&
                      vol >= V[i].lo && vol <= V[i].hi && (raw == V[i].in),
                  "duck params: volume %g%s -> how %d level %f (%u)", V[i].in, V[i].is_int ? " (integer)" : "", how, vol, ms);
            hmi_audio_duck_vol_text(raw, how, vol, vt, sizeof vt);
            CHECK(!strcmp(vt, V[i].text), "duck params: volume text %s (%s)", V[i].text, vt);
        }
    }
    CHECK(!duck_doc(&d, buf, sizeof buf, 250.4, -20, 1, 0) && hmi_audio_duck_params(&d, bp_root(&d), &ms, &vol, NULL, NULL) == 1 &&
              ms == 250 && vol > 0.0999 && vol < 0.1001,
          "duck params: real durationMs, raw/how not asked for (%u %f)", ms, vol);
    CHECK(!duck_doc(&d, buf, sizeof buf, 9e9, -20, 1, 0) && hmi_audio_duck_params(&d, bp_root(&d), &ms, &vol, NULL, NULL) == 1 && ms == 60000,
          "duck params: durationMs clamped (%u)", ms);
    {
        double raw = 0;
        int how = -1;
        char vt[64];
        CHECK(!duck_doc(&d, buf, sizeof buf, -1, NOVOL, 0, 0) && hmi_audio_duck_params(&d, bp_root(&d), &ms, &vol, &raw, &how) == 1 &&
                  ms == 0 && vol < 0 && raw != raw && how == HA_VOL_NONE,
              "duck params: absent (%u %f %d)", ms, vol, how);
        hmi_audio_duck_vol_text(raw, how, vol, vt, sizeof vt);
        CHECK(!strcmp(vt, "(none)"), "duck params: absent volume text (%s)", vt);
    }
    CHECK(hmi_audio_duck_params(NULL, 0, &ms, &vol, NULL, NULL) == 0 && ms == 0 && vol < 0, "duck params: no document");
    /* datagrams */
    hmi_audio_init(&a, port, 1000);
    CHECK(a.duck_relay == 1, "duck_relay on by default");
    hmi_audio_unduck(&a, 0, "teardown", 100);
    CHECK(hau_none(fd) && a.seq == 0, "no duck outstanding: no unduck of our own");
    hmi_audio_duck(&a, 500, 0.2, 100);
    CHECK(!hau_recv(fd, got, sizeof got) && !strcmp(got, "WLAUDIO 1 1 duck 500 0.200\n") && a.ducked, "duck datagram (%s)", got);
    hmi_audio_unduck(&a, 300, NULL, 200);
    CHECK(!hau_recv(fd, got, sizeof got) && !strcmp(got, "WLAUDIO 1 2 unduck 300\n") && !a.ducked, "the phone's unduck (%s)", got);
    hmi_audio_unduck(&a, 300, NULL, 250);
    CHECK(!hau_recv(fd, got, sizeof got) && !strcmp(got, "WLAUDIO 1 3 unduck 300\n"), "the phone's unduck: always relayed (%s)", got);
    hmi_audio_duck(&a, 800, -1, 300);
    CHECK(!hau_recv(fd, got, sizeof got) && !strcmp(got, "WLAUDIO 1 4 duck 800 -\n"), "no volume: - (%s)", got);
    hmi_audio_unduck(&a, 0, "stream 101 teardown", 400);
    CHECK(!hau_recv(fd, got, sizeof got) && !strcmp(got, "WLAUDIO 1 5 unduck 800\n") && !a.ducked,
          "outstanding duck: our unduck with the duck's durationMs (%s)", got);
    hmi_audio_duck(&a, 500, 0.5, 500);
    CHECK(!hau_recv(fd, got, sizeof got) && strstr(got, " duck 500 0.500\n"), "duck again (%s)", got);
    hmi_audio_close(&a);
    CHECK(!hau_recv(fd, got, sizeof got) && !strcmp(got, "WLAUDIO 1 7 unduck 500\n"), "exit with a duck outstanding: unduck (%s)", got);
    /* switched off */
    hmi_audio_init(&a, port, 1000);
    a.duck_relay = 0;
    hmi_audio_duck(&a, 500, 0.2, 100);
    hmi_audio_unduck(&a, 500, NULL, 200);
    CHECK(hau_none(fd) && !a.ducked && a.seq == 0, "duck_relay off: nothing sent");
    hmi_audio_close(&a);
    CHECK(hau_none(fd), "duck_relay off: nothing at exit");
}

static void hmi_audio_tests(void)
{
    static ap_conf c;
    static ap_media m;
    static ap_ctl t;
    static ap_session ss;
    ap_stream st;
    uint16_t port = 0;
    int fd = net_udp_bind("127.0.0.1", 0, &port);
    char got[256], cmd[128], reply[512], err[120], sp[300];
    hmi_audio a;
    CHECK(fd >= 0 && port, "a loopback port for the fake HMI package");
    CHECK(hmi_audio_kind(100, "telephony") == HA_PHONE && hmi_audio_kind(100, "speechRecognition") == HA_SPEECH &&
              hmi_audio_kind(100, "alert") == HA_ALERT && hmi_audio_kind(100, "media") == HA_MEDIA &&
              hmi_audio_kind(100, "default") == HA_MEDIA && hmi_audio_kind(102, "media") == HA_MEDIA && hmi_audio_kind(101, "alert") == HA_NONE,
          "kinds: 100 by audioType (as the factory main audio type), 102 media, 101 none (the factory opens it without asking)");
    CHECK(hmi_audio_parse("phone") == HA_PHONE && hmi_audio_parse("none") == HA_NONE && hmi_audio_parse("loud") == -1, "kind names");
    /* the module alone */
    hmi_audio_init(&a, port, 1000);
    hmi_audio_set_streams(&a, 1u << HA_MEDIA, 100);
    CHECK(!hau_recv(fd, got, sizeof got) && !strcmp(got, "WLAUDIO 1 1 want media on\n"), "want media on (%s)", got);
    hmi_audio_set_streams(&a, 1u << HA_MEDIA, 200);
    CHECK(hau_none(fd), "unchanged: nothing sent");
    hmi_audio_set_streams(&a, (1u << HA_MEDIA) | (1u << HA_PHONE), 300);
    CHECK(!hau_recv(fd, got, sizeof got) && !strcmp(got, "WLAUDIO 1 2 want phone on\n") && hau_none(fd), "only the changed kind (%s)", got);
    hmi_audio_tick(&a, 1200);
    CHECK(hau_none(fd) && hmi_audio_timeout_ms(&a, 1200) == 100, "no refresh before refresh_ms");
    hmi_audio_tick(&a, 298); /* a round's clock read before the datagram (media.c sends with a fresh one) */
    CHECK(hau_none(fd) && hmi_audio_timeout_ms(&a, 298) == 1002, "a tick older than the last datagram: no refresh (no wrap)");
    hmi_audio_tick(&a, 1300);
    CHECK(!hau_recv(fd, got, sizeof got) && !strcmp(got, "WLAUDIO 1 3 wants media,phone\n"), "refresh: the whole set (%s)", got);
    CHECK(hmi_audio_granted(&a, "phone", "2") == 0 && a.granted == HA_PHONE && !strcmp(a.grant_seq, "2"), "grant recorded");
    CHECK(hmi_audio_granted(&a, "loud", "2") == -1 && a.granted == HA_PHONE, "bad kind refused");
    hmi_audio_set_streams(&a, 0, 1400);
    CHECK(!hau_recv(fd, got, sizeof got) && !strcmp(got, "WLAUDIO 1 4 want media off\n") && !hau_recv(fd, got, sizeof got) &&
              !strcmp(got, "WLAUDIO 1 5 want phone off\n"),
          "all off: one datagram per kind");
    hmi_audio_tick(&a, 2400);
    hmi_audio_tick(&a, 3400);
    hmi_audio_tick(&a, 4400);
    CHECK(!hau_recv(fd, got, sizeof got) && !strcmp(got, "WLAUDIO 1 6 wants none\n") && !hau_recv(fd, got, sizeof got) &&
              !hau_recv(fd, got, sizeof got) && !strcmp(got, "WLAUDIO 1 8 wants none\n"),
          "three \"wants none\" refreshes after the set became empty");
    hmi_audio_tick(&a, 5400);
    CHECK(hau_none(fd) && hmi_audio_timeout_ms(&a, 5400) == -1, "then quiet");
    CHECK(hmi_audio_manual(&a, HA_SPEECH, 1, 6000) == 0 && !hau_recv(fd, got, sizeof got) && !strcmp(got, "WLAUDIO 1 9 want speech on\n") &&
              hmi_audio_manual(&a, HA_NONE, 1, 6000) == -1,
          "manual want (ctl)");
    hmi_audio_close(&a);
    /* issue #11 tester 2026-12-16: a new stream of a kind already wanted (music 102 while the voice message's 100 holds media)
       says "want media on" again, so wl checks the grant; a kind not wanted, or not announced yet, says nothing extra */
    hmi_audio_init(&a, port, 1000);
    hmi_audio_set_streams(&a, 1u << HA_MEDIA, 100);
    CHECK(!hau_recv(fd, got, sizeof got) && !strcmp(got, "WLAUDIO 1 1 want media on\n"), "again: first want (%s)", got);
    hmi_audio_set_streams(&a, 1u << HA_MEDIA, 200);
    hmi_audio_stream_started(&a, HA_MEDIA, 200);
    CHECK(!hau_recv(fd, got, sizeof got) && !strcmp(got, "WLAUDIO 1 2 want media on\n") && hau_none(fd), "again: a new media stream (%s)", got);
    hmi_audio_stream_started(&a, HA_PHONE, 300);
    CHECK(hau_none(fd), "again: a kind not wanted: nothing");
    hmi_audio_close(&a);
    hmi_audio_init(&a, 0, 1000);
    hmi_audio_set_streams(&a, 1u << HA_MEDIA, 100);
    CHECK(a.fd < 0 && a.datagrams == 0 && hmi_audio_timeout_ms(&a, 100) == -1, "port 0: off");
    hmi_audio_close(&a);
    duck_tests(fd, port);

    /* through media and the command port: streams, session file, grants; ducking as v2.2.2 (duck_mode = factory) */
    ap_conf_defaults(&c);
    strcpy(c.duck_mode, "factory");
    strcpy(c.video_backend, "none");
    strcpy(c.audio_sink, "none");
    c.cluster_enable = 0;
    c.hmi_audio_port = port;
    snprintf(c.hmi_session_path, sizeof c.hmi_session_path, "%s/hauhmi/session", g_dir);
    snprintf(c.hmi_request_path, sizeof c.hmi_request_path, "%s/hauhmi/request", g_dir);
    snprintf(sp, sizeof sp, "%s", c.hmi_session_path);
    CHECK(media_init(&m, &c, err, sizeof err) == 0, "media_init (%s)", err);
    memset(&t, 0, sizeof t);
    t.c = &c;
    t.m = &m;
    memset(&ss, 0, sizeof ss);
    strcpy(ss.phone_name, "Test");
    strcpy(ss.phone_device_id, "AA:BB:CC:DD:EE:01");
    m.cb.session_start(m.cb.ctx, &ss);
    CHECK(file_has(sp, "\nroute=b\n") && file_has(sp, "state=offered\n"), "session file says route=b");
    { /* visit 5: the phone's OEM icon -> requestUI -> oemui= in the session file (the HMI package calls oemAppSelected) */
        ap_session other;
        bp_obj none = 0;
        CHECK(!file_has(sp, "oemui="), "no oemui= before a requestUI");
        media_phone_command(&m, &ss, "requestUI", NULL, none);
        CHECK(file_has(sp, "\noemui=1\n") && m.oem_ui == 1, "requestUI: oemui=1 in the session file");
        media_phone_command(&m, &ss, "requestUI", NULL, none);
        CHECK(file_has(sp, "\noemui=2\n"), "every requestUI counts (the package debounces the burst)");
        memset(&other, 0, sizeof other);
        media_phone_command(&m, &other, "requestUI", NULL, none);
        CHECK(file_has(sp, "\noemui=2\n") && m.oem_ui == 2, "requestUI of another session: ignored");
    }
    memset(&st, 0, sizeof st);
    st.type = 100;
    strcpy(st.audio_type, "telephony");
    m.cb.stream_setup(m.cb.ctx, &ss, &st);
    CHECK(!hau_recv(fd, got, sizeof got) && strstr(got, " want phone on\n"), "stream 100 telephony: want phone on (%s)", got);
    st.type = 101;
    strcpy(st.audio_type, "alert");
    m.cb.stream_setup(m.cb.ctx, &ss, &st);
    CHECK(hau_none(fd), "stream 101: no want");
    { /* ducking through media: the phone's duckAudio of the HMI's session, its unduck at the 101 teardown */
        bp_doc dd;
        uint8_t db[256];
        ap_session other;
        CHECK(!duck_doc(&dd, db, sizeof db, 500, -20.0, 0, 0), "duck plist (iOS: -20.0 dB)");
        media_phone_command(&m, &ss, "duckAudio", &dd, bp_root(&dd));
        CHECK(!hau_recv(fd, got, sizeof got) && strstr(got, " duck 500 0.100\n") && m.hau.ducked,
              "media: duckAudio relayed, -20 dB as the linear level 0.100 (%s)", got);
        memset(&other, 0, sizeof other);
        media_phone_command(&m, &other, "unduckAudio", &dd, bp_root(&dd));
        CHECK(hau_none(fd) && m.hau.ducked, "media: unduckAudio of another session: not relayed");
        m.cb.stream_teardown(m.cb.ctx, &other, &st);
        CHECK(hau_none(fd) && m.hau.ducked, "media: 101 teardown of another session: no unduck");
        m.cb.stream_teardown(m.cb.ctx, &ss, &st);
        CHECK(!hau_recv(fd, got, sizeof got) && strstr(got, " unduck 500\n") && !m.hau.ducked, "media: 101 teardown unducks (%s)", got);
        m.cb.stream_teardown(m.cb.ctx, &ss, &st);
        CHECK(hau_none(fd), "media: a second teardown: nothing");
        media_phone_command(&m, &ss, "duckAudio", &dd, bp_root(&dd));
        CHECK(!hau_recv(fd, got, sizeof got) && strstr(got, " duck 500 0.100\n"), "media: duck again (%s)", got);
        media_phone_command(&m, &ss, "unduckAudio", &dd, bp_root(&dd));
        CHECK(!hau_recv(fd, got, sizeof got) && strstr(got, " unduck 500\n") && !m.hau.ducked, "media: unduckAudio relayed (%s)", got);
        media_phone_command(&m, &ss, "duckAudio", &dd, bp_root(&dd));
        CHECK(!hau_recv(fd, got, sizeof got) && strstr(got, " duck 500 "), "media: duck before the session end (%s)", got);
        CHECK(strstr((snprintf(cmd, sizeof cmd, "status"), ctl_exec(&t, cmd, reply, sizeof reply)), " duck=factory ducked=on duckpath=factory") != NULL, "status: duck=factory ducked=on duckpath=factory (%s)", reply);
        m.cb.session_end(m.cb.ctx, &other);
        CHECK(hau_none(fd) && m.hau.ducked, "media: end of another session: no unduck");
        m.hau.duck_relay = 0;
        media_phone_command(&m, &ss, "unduckAudio", &dd, bp_root(&dd));
        CHECK(hau_none(fd) && m.hau.ducked, "media: duck_relay off: nothing relayed");
        m.hau.duck_relay = 1;
        st.type = 101;
        m.cb.stream_setup(m.cb.ctx, &ss, &st);
        CHECK(hau_none(fd), "stream 101 again: no want");
    }
#define HRUN(s) (snprintf(cmd, sizeof cmd, "%s", s), ctl_exec(&t, cmd, reply, sizeof reply))
    CHECK(!strcmp(HRUN("audio granted phone 1"), "ok") && m.hau.granted == HA_PHONE, "ctl: audio granted (no session needed)");
    CHECK(!strcmp(HRUN("WC hmi start 800 480\n"), "ok") && m.hau.hmi_started && m.hau.hmi_w == 800, "ctl: hmi start");
    CHECK(strstr(HRUN("status"), "hmiaudio=phone/phone hmi=started") != NULL, "status shows want/grant (%s)", reply);
    CHECK(!strncmp(HRUN("audio granted loud"), "err usage", 9) && !strncmp(HRUN("audio want x on"), "err usage", 9) &&
              !strncmp(HRUN("hmi start x 1"), "err usage", 9) && !strncmp(HRUN("audio"), "err usage", 9),
          "ctl: usage errors");
    st.type = 100;
    m.cb.stream_teardown(m.cb.ctx, &ss, &st);
    CHECK(!hau_recv(fd, got, sizeof got) && strstr(got, " want phone off\n"), "teardown: want phone off (%s)", got);
    CHECK(!strcmp(HRUN("audio want media on"), "ok") && !hau_recv(fd, got, sizeof got) && strstr(got, " want media on\n"), "ctl: audio want");
    CHECK(!strcmp(HRUN("hmi stop"), "ok") && !m.hau.hmi_started, "ctl: hmi stop");
    m.cb.session_end(m.cb.ctx, &ss);
    {
        struct stat sb;
        CHECK(stat(sp, &sb) != 0 && m.hau.sent == (1u << HA_MEDIA), "session end: file removed, the manual want stays");
    }
    CHECK(!hau_recv(fd, got, sizeof got) && strstr(got, " unduck 500\n") && !m.hau.ducked, "session end: the outstanding duck undone (%s)", got);
    media_free(&m);
    close(fd);
#undef HRUN
}

static void media_conf(ap_conf *c, const char *tag);

/* ---------------- soft ducking (softduck.h, duck_mode = soft) ---------------- */
struct rec_sink {
    audio_sink base;
    int16_t pcm[16384];
    size_t n;                 /* samples recorded */
    unsigned calls;
    const int16_t *last;
    int64_t due[16];
};
static int rec_write(audio_sink *b, const int16_t *pcm, size_t frames, unsigned rate, unsigned ch, int64_t due)
{
    struct rec_sink *r = (struct rec_sink *)b;
    (void)rate;
    if (r->calls < 16)
        r->due[r->calls] = due;
    r->calls++;
    r->last = pcm;
    if (r->n + frames * ch <= sizeof r->pcm / sizeof r->pcm[0]) {
        memcpy(r->pcm + r->n, pcm, frames * ch * sizeof *pcm);
        r->n += frames * ch;
    }
    return 0;
}
static void rec_close(audio_sink *b) { (void)b; }
static const struct audio_sink_ops REC_OPS = {rec_write, NULL, NULL, rec_close};

static void softduck_unit_tests(void)
{
    static int16_t in[8192], out[8192];
    static struct rec_sink rec;
    sd_ramp g;
    audio_sink *s;
    size_t i;
    int ok, mono;
    unsigned prev;
    /* ramp: endpoints, shape, no click */
    sd_ramp_init(&g, SD_UNITY);
    for (i = 0; i < 4000; i++)
        out[i] = 32767;
    sd_ramp_run(&g, out, 100, 1);
    CHECK(sd_ramp_flat_unity(&g) && out[0] == 32767 && out[99] == 32767, "ramp: 1.0 leaves the samples as they are");
    sd_ramp_to(&g, 8192, 1000);
    sd_ramp_run(&g, out, 4000, 1);
    mono = 1;
    for (i = 1; i < 4000; i++)
        mono &= out[i] <= out[i - 1] && out[i - 1] - out[i] <= 26; /* 0.75 * 32767 / 1000 = 24.6 per frame at most */
    CHECK(out[0] == 32767 && mono, "ramp down: starts at 1.0, falls smoothly (no step above one frame's share)");
    CHECK(out[500] > 20479 - 30 && out[500] < 20479 + 30, "ramp: linear, half way at frame 500 (%d)", out[500]);
    CHECK(sd_ramp_gain(&g) == 8192 && sd_ramp_target(&g) == 8192 && out[1000] == 8192 && out[3999] == 8192,
          "ramp: exactly at the target after its frames (%u %d)", sd_ramp_gain(&g), out[1000]);
    /* turning around mid-ramp: no jump */
    sd_ramp_init(&g, SD_UNITY);
    sd_ramp_to(&g, 3277, 1000);
    for (i = 0; i < 1000; i++)
        out[i] = 20000;
    sd_ramp_run(&g, out, 500, 1);
    prev = sd_ramp_gain(&g);
    sd_ramp_to(&g, SD_UNITY, 200);
    sd_ramp_run(&g, out + 500, 500, 1);
    ok = out[500] >= out[499] - 20 && out[500] - out[499] <= 60; /* one more step down at most, then up */
    for (i = 501; i < 1000; i++)
        ok &= out[i] >= out[i - 1];
    CHECK(ok && prev < SD_UNITY && sd_ramp_gain(&g) == SD_UNITY && out[999] == 20000 && sd_ramp_flat_unity(&g),
          "ramp: a new target mid-ramp goes on from where it is, back to 1.0 exactly (%d %d)", out[499], out[500]);
    /* clipping-safe and never louder; stereo frames share one gain */
    {
        unsigned seed = 12345, gains[] = {SD_UNITY, 32767, 16384, 1638, 1, 0};
        size_t k;
        ok = 1;
        for (k = 0; k < sizeof gains / sizeof gains[0]; k++) {
            for (i = 0; i < 4096; i++) {
                seed = seed * 1103515245u + 12345u;
                in[i] = i < 4 ? (int16_t)(i & 1 ? 32767 : -32768) : (int16_t)(seed >> 16);
            }
            memcpy(out, in, sizeof in);
            sd_ramp_init(&g, gains[k]);
            sd_ramp_run(&g, out, 2048, 2);
            for (i = 0; i < 4096; i++)
                ok &= (out[i] >= 0 ? out[i] : -out[i]) <= (in[i] >= 0 ? in[i] : -in[i]) && (!out[i] || (in[i] < 0) == (out[i] < 0));
            if (gains[k] == SD_UNITY)
                ok &= !memcmp(in, out, 4096 * sizeof in[0]);
            if (gains[k] == 0)
                for (i = 0; i < 4096; i++)
                    ok &= out[i] == 0;
        }
        sd_ramp_init(&g, 16384);
        out[0] = -32768;
        out[1] = 32767;
        sd_ramp_run(&g, out, 1, 2);
        CHECK(ok && out[0] == -16384 && out[1] == 16384, "gain: full-scale samples stay in range, never louder, 1.0 exact, 0 silent (%d %d)",
              out[0], out[1]);
        sd_ramp_init(&g, SD_UNITY);
        sd_ramp_to(&g, 0, 10);
        for (i = 0; i < 40; i++)
            out[i] = 10000;
        sd_ramp_run(&g, out, 20, 2);
        ok = 1;
        for (i = 0; i < 40; i += 2)
            ok &= out[i] == out[i + 1];
        CHECK(ok, "stereo: both channels of a frame get the same gain");
    }
    /* the sink: pass-through at 1.0, alignment by the frame's play-out time, chunks, a pending change replaced */
    memset(&rec, 0, sizeof rec);
    rec.base.ops = &REC_OPS;
    s = sd_sink_open(&rec.base, SD_UNITY);
    for (i = 0; i < 8192; i++)
        in[i] = 30000;
    CHECK(s && sink_write(s, in, 1024, 48000, 2, 0) == 0 && rec.last == in && rec.calls == 1,
          "sink: at 1.0 the block goes through untouched (no copy)");
    sd_sink_set(s, 8192, 100, 1000000);
    CHECK(sd_sink_target(s) == 8192 && sd_sink_gain(s) == SD_UNITY, "sink: a change waits for its time");
    rec.n = 0;
    sink_write(s, in, 1024, 48000, 2, 500000);
    ok = 1;
    for (i = 0; i < 2048; i++)
        ok &= rec.pcm[i] == 30000;
    CHECK(ok && sd_sink_gain(s) == SD_UNITY, "sink: a block due before the command's time keeps its gain (played before it)");
    rec.n = 0;
    sink_write(s, in, 1024, 48000, 2, 1000000 - 10000); /* 480 frames before the command's time, the rest after it */
    ok = 1;
    for (i = 0; i < 2 * 481; i++)
        ok &= rec.pcm[i] == 30000;
    CHECK(ok && rec.pcm[2 * 482] < 30000 && rec.pcm[2 * 1023] < rec.pcm[2 * 482], "sink: the ramp starts at the first frame due at the "
          "command's time, sample exact inside the block (%d %d %d)", rec.pcm[2 * 480], rec.pcm[2 * 482], rec.pcm[2 * 1023]);
    rec.n = 0;
    rec.calls = 0;
    sink_write(s, in, 3000, 48000, 2, 2000000); /* 100 ms = 4800 frames: 544 done, the rest of the ramp in here */
    CHECK(rec.calls == 3 && rec.due[0] == 2000000 && rec.due[1] == 2000000 + 1024 * 1000000 / 48000 &&
              rec.due[2] == 2000000 + 2048 * 1000000 / 48000,
          "sink: a long block goes on in chunks, each with its own play-out time (%u)", rec.calls);
    rec.n = 0;
    sink_write(s, in, 2000, 48000, 2, 3000000);
    CHECK(sd_sink_gain(s) == 8192 && rec.pcm[2 * 1999] == 7500 && sd_sink_frames_scaled(s) > 4000,
          "sink: at the target after the ramp time (%u %d)", sd_sink_gain(s), rec.pcm[2 * 1999]);
    sd_sink_set(s, 16384, 50, 5000000);
    sd_sink_set(s, SD_UNITY, 50, 5000000);
    rec.n = 0;
    sink_write(s, in, 4000, 48000, 2, 5000000); /* in[] holds 4096 stereo frames */
    CHECK(sd_sink_gain(s) == SD_UNITY && rec.pcm[2 * 3999] == 30000 && rec.pcm[0] == 7500,
          "sink: a newer change replaces one not yet started; back to 1.0 (%u %d %d)", sd_sink_gain(s), rec.pcm[0], rec.pcm[2 * 3999]);
    rec.calls = 0;
    sink_write(s, in, 512, 48000, 2, 6000000);
    CHECK(rec.last == in && rec.calls == 1, "sink: back at 1.0: untouched again");
    sink_close(s);
}

static int log_has(const char *needle)
{
    char p[600], *t;
    int r;
    snprintf(p, sizeof p, "%s/media.log", g_dir);
    t = log_text(p);
    r = t && strstr(t, needle) != NULL;
    free(t);
    return r;
}

static int log_count(const char *needle)
{
    char p[600], *t, *q;
    int n = 0;
    snprintf(p, sizeof p, "%s/media.log", g_dir);
    t = log_text(p);
    for (q = t; q && (q = strstr(q, needle)) != NULL; q += strlen(needle))
        n++;
    free(t);
    return n;
}

static void hau_drain(int fd)
{
    char b[128];
    while (!hau_none(fd))
        hau_recv(fd, b, sizeof b);
}

/* drains the fake HMI port: the duck / unduck datagrams among what came (want / wants are not counted); the last one in last */
static char g_last_duck[128];
static int hau_ducks(int fd)
{
    char b[128];
    int n = 0;
    while (!hau_none(fd))
        if (!hau_recv(fd, b, sizeof b) && (strstr(b, " duck ") || strstr(b, " unduck "))) {
            n++;
            snprintf(g_last_duck, sizeof g_last_duck, "%s", b);
        }
    return n;
}

/* soft mode's choice: CarPlay music of that session on (a 102 SETUP, the HMI's grant media) or its 102 torn down */
static void sd_music(ap_media *m, ap_session *ss, int fd, int on)
{
    ap_stream st;
    memset(&st, 0, sizeof st);
    st.used = 1;
    st.type = AP_ST_MAIN_HIGH_AUDIO;
    strcpy(st.audio_type, "media");
    st.audio_format = 0x800000ull;
    st.spf = 1024;
    st.dfd = -1;
    if (on) {
        m->cb.stream_setup(m->cb.ctx, ss, &st);
        hmi_audio_granted(&m->hau, "media", "1");
    } else
        m->cb.stream_teardown(m->cb.ctx, ss, &st);
    hau_drain(fd);
}

/* the main loop's part: modes, no datagram to the HMI while CarPlay music plays, every way back to 1.0, the log, the status */
static void softduck_media_tests(void)
{
    static ap_conf c;
    static ap_media m;
    static ap_ctl t;
    static ap_session ss, other;
    ap_stream st;
    bp_doc dd;
    uint8_t db[256];
    uint16_t port = 0;
    int fd = net_udp_bind("127.0.0.1", 0, &port);
    char err[120], cmd[64], reply[512];
    CHECK(fd >= 0 && port, "soft duck: a loopback port for the fake HMI package");
    media_conf(&c, "sduck");
    strcpy(c.video_backend, "none");
    c.hmi_audio_port = port;
    CHECK(media_init(&m, &c, err, sizeof err) == 0 && m.duck_mode == AP_DUCK_SOFT && m.hau.duck_relay,
          "soft duck: the default mode; the HMI relay ready for the car's source (%s)", err);
    CHECK(log_has("ducking: soft (CarPlay music playing: airplayd lowers it, nothing to the HMI; else the car's source: relayed to the HMI, connection 155)"),
          "soft duck: the mode logged at start");
    memset(&t, 0, sizeof t);
    t.c = &c;
    t.m = &m;
    memset(&ss, 0, sizeof ss);
    memset(&other, 0, sizeof other);
    strcpy(ss.phone_name, "Test");
    strcpy(ss.phone_device_id, "AA:BB:CC:DD:EE:02");
    m.cb.session_start(m.cb.ctx, &ss);
    while (!hau_none(fd)) /* the session's own datagrams (none expected, but never let them count below) */
        hau_recv(fd, cmd, sizeof cmd);
#define SRUN(s) (snprintf(cmd, sizeof cmd, "%s", s), ctl_exec(&t, cmd, reply, sizeof reply))
    CHECK(strstr(SRUN("status"), " duck=soft ducked=off duckpath=none") != NULL, "soft duck: status duck=soft ducked=off duckpath=none (%s)", reply);
    sd_music(&m, &ss, fd, 1);
    /* duck, volume from the phone (iOS: -20.0 dB = 0.1) */
    CHECK(!duck_doc(&dd, db, sizeof db, 500, -20.0, 0, 0), "duck plist");
    m.sduck_lines = 0;
    {
        unsigned long seq = m.hau.seq;
        media_phone_command(&m, &ss, "duckAudio", &dd, bp_root(&dd));
        CHECK(!hau_ducks(fd) && !m.hau.ducked && m.hau.seq == seq, "soft duck: CarPlay music plays: no WLAUDIO datagram to the HMI (no connection 155)");
    }
    CHECK(m.sduck_on && m.sduck_q15 == 3277 && m.sduck_ms == 500 && m.duck_path == MEDIA_DUCK_SOFT &&
              log_has("/command duckAudio durationMs=500 volume=-20.0 dB (level 0.100)") &&
              log_has("duck soft (CarPlay music): 0.100 over 500 ms") && !log_has("read as linear"),
          "soft duck: the phone's volume and duration (%u %u)", m.sduck_q15, m.sduck_ms);
    CHECK(strstr(SRUN("status"), " duck=soft ducked=on duckpath=soft") != NULL, "soft duck: status ducked=on duckpath=soft (%s)", reply);
    {
        int to = media_timeout_ms(&m, ap_now_ns());
        CHECK(to >= 0 && to <= 500, "soft duck: the loop wakes for the safety timer (%d)", to);
    }
    /* again while ducked, nothing from the phone: duck_soft_level, the default ramp */
    CHECK(!duck_doc(&dd, db, sizeof db, -1, NOVOL, 0, 0), "duck plist without params");
    m.sduck_lines = 0;
    media_phone_command(&m, &ss, "duckAudio", &dd, bp_root(&dd));
    CHECK(m.sduck_on && m.sduck_q15 == 8192 && m.sduck_ms == 250 && !hau_ducks(fd) &&
              log_has("duck soft (CarPlay music): 0.250 over 250 ms (no usable volume from the phone: duck_soft_level) (again while ducked)"),
          "soft duck: again while ducked: retargeted (%u %u)", m.sduck_q15, m.sduck_ms);
    /* clamps */
    CHECK(!duck_doc(&dd, db, sizeof db, 5, -144.0, 0, 0), "duck plist 5 ms volume -144 dB");
    m.sduck_lines = 0;
    media_phone_command(&m, &ss, "duckAudio", &dd, bp_root(&dd));
    CHECK(m.sduck_q15 == 1638 && m.sduck_ms == 50, "soft duck: -144 dB -> the floor 0.05, 5 ms -> 50 ms (%u %u)", m.sduck_q15, m.sduck_ms);
    CHECK(!duck_doc(&dd, db, sizeof db, 500, -12.0, 0, 0), "duck plist volume -12 dB (hypercar)");
    m.sduck_lines = 0;
    media_phone_command(&m, &ss, "duckAudio", &dd, bp_root(&dd));
    CHECK(m.sduck_q15 == 8231, "soft duck: -12 dB -> 0.251 (%u)", m.sduck_q15);
    CHECK(!duck_doc(&dd, db, sizeof db, 500, 0.0, 0, 0), "duck plist volume 0 dB");
    m.sduck_lines = 0;
    media_phone_command(&m, &ss, "duckAudio", &dd, bp_root(&dd));
    CHECK(m.sduck_q15 == SD_UNITY && log_has("/command duckAudio durationMs=500 volume=0.0 dB (level 1.000)"),
          "soft duck: 0 dB = unchanged, 1.0 (%u)", m.sduck_q15);
    CHECK(!duck_doc(&dd, db, sizeof db, 500, 5.0, 0, 0), "duck plist volume 5 (invalid)");
    m.sduck_lines = 0;
    media_phone_command(&m, &ss, "duckAudio", &dd, bp_root(&dd));
    CHECK(m.sduck_q15 == 8192 && log_has("volume=5.000 invalid (none)"), "soft duck: volume 5 invalid -> duck_soft_level (%u)", m.sduck_q15);
    CHECK(!duck_doc(&dd, db, sizeof db, 500, 0.25, 0, 0), "duck plist volume 0.25 (linear)");
    m.sduck_lines = 0;
    media_phone_command(&m, &ss, "duckAudio", &dd, bp_root(&dd));
    CHECK(m.sduck_q15 == 8192 && m.duck_lin_logged && log_has("volume=0.250 linear (level 0.250)") &&
              log_has("/command duckAudio: volume 0.250 read as linear (the phone sends dB; logged once)"),
          "soft duck: volume 0.25 read as linear, named once (%u)", m.sduck_q15);
    CHECK(!duck_doc(&dd, db, sizeof db, 9000, 1, 0, 1), "duck plist 9000 ms volume 1");
    m.sduck_lines = 0;
    media_phone_command(&m, &ss, "duckAudio", &dd, bp_root(&dd));
    CHECK(m.sduck_q15 == SD_UNITY && m.sduck_ms == 1000, "soft duck: volume 1 (linear) stays 1.0, 9000 ms -> 1000 ms (%u %u)", m.sduck_q15, m.sduck_ms);
    /* the phone's unduck; another session's commands do nothing */
    CHECK(!duck_doc(&dd, db, sizeof db, 300, NOVOL, 0, 0), "unduck plist");
    m.sduck_lines = 0;
    media_phone_command(&m, &other, "unduckAudio", &dd, bp_root(&dd));
    CHECK(m.sduck_on, "soft duck: another session's unduck: ignored");
    m.sduck_lines = 0;
    media_phone_command(&m, &ss, "unduckAudio", &dd, bp_root(&dd));
    CHECK(!m.sduck_on && !hau_ducks(fd) && log_has("unduck soft over 300 ms"), "soft duck: the phone's unduck, nothing to the HMI");
    m.sduck_lines = 0;
    media_phone_command(&m, &ss, "unduckAudio", &dd, bp_root(&dd));
    CHECK(!m.sduck_on && !hau_ducks(fd) && log_has("unduck over 300 ms: no duck in force, nothing to do"), "soft duck: unduck while not ducked: nothing");
    m.sduck_lines = 0;
    media_phone_command(&m, &other, "duckAudio", &dd, bp_root(&dd));
    CHECK(!m.sduck_on, "soft duck: another session's duck: ignored");
    /* every safety way back */
    memset(&st, 0, sizeof st);
    st.type = AP_ST_ALT_AUDIO;
    m.sduck_lines = 0;
    media_phone_command(&m, &ss, "duckAudio", &dd, bp_root(&dd));
    m.sduck_lines = 0;
    m.cb.stream_teardown(m.cb.ctx, &other, &st);
    CHECK(m.sduck_on, "soft duck: 101 teardown of another session: still ducked");
    m.sduck_lines = 0;
    m.cb.stream_teardown(m.cb.ctx, &ss, &st);
    CHECK(!m.sduck_on && log_has("unduck soft (safety: stream 101 teardown) over 300 ms"), "soft duck: the prompt stream's teardown undoes it");
    m.sduck_lines = 0;
    media_phone_command(&m, &ss, "duckAudio", &dd, bp_root(&dd));
    st.type = AP_ST_MAIN_HIGH_AUDIO;
    m.sduck_lines = 0;
    m.cb.stream_teardown(m.cb.ctx, &other, &st);
    CHECK(m.sduck_on && !log_has("unduck soft (safety: stream 102 teardown)"), "soft duck: a music stream teardown keeps the duck");
    m.sduck_lines = 0;
    m.cb.stream_teardown(m.cb.ctx, &ss, &st);
    CHECK(m.sduck_on && m.sduck_q15 != SD_UNITY, "soft duck: a 102 teardown of the HMI session too: the duck stays (a new 102 opens ducked)");
    st.type = AP_ST_ALT_AUDIO;
    m.sduck_lines = 0;
    m.cb.stream_teardown(m.cb.ctx, &ss, &st);
    CHECK(!m.sduck_on && m.duck_path == MEDIA_DUCK_NONE && !hau_ducks(fd), "soft duck: the 101 teardown ends the duck after the 102 ones");
    sd_music(&m, &ss, fd, 1);
    m.sduck_lines = 0;
    {
        /* the main loop's round clock is taken before the round's events (airplayd_main.c: poll, handlers, media_tick(now)):
           the duck is stamped after it; car 2026-12-21 (#11): the safety unduck fired 0-1 ms after every duck */
        uint64_t round_ns = ap_now_ns() - 2000000ull;
        int before = log_count("no unduck within");
        media_phone_command(&m, &ss, "duckAudio", &dd, bp_root(&dd));
        media_tick(&m, round_ns);
        CHECK(m.sduck_on && m.duck_path == MEDIA_DUCK_SOFT && log_count("no unduck within") == before,
              "soft duck: a tick with the round's clock taken before the duck keeps the duck (no wrap of the safety timer)");
        CHECK(media_timeout_ms(&m, round_ns) > 0, "soft duck: the poll timeout with an earlier round clock is not 0");
    }
    m.sduck_lines = 0;
    media_tick(&m, ap_now_ns() + 19000000000ull);
    CHECK(m.sduck_on, "soft duck: still ducked 19 s later");
    m.sduck_lines = 0;
    media_tick(&m, ap_now_ns() + 20100000000ull);
    CHECK(!m.sduck_on && m.duck_path == MEDIA_DUCK_NONE && !hau_ducks(fd) && log_has("unduck soft (safety: no unduck within 20000 ms)"),
          "soft duck: back by itself after duck_soft_max_ms");
    m.sduck_lines = 0;
    media_phone_command(&m, &ss, "duckAudio", &dd, bp_root(&dd));
    m.sduck_lines = 0;
    m.cb.session_end(m.cb.ctx, &other);
    CHECK(m.sduck_on, "soft duck: another session's end: still ducked");
    m.sduck_lines = 0;
    m.cb.session_end(m.cb.ctx, &ss);
    CHECK(!m.sduck_on && log_has("unduck soft (safety: session end)") && strstr(SRUN("status"), " ducked=off") != NULL,
          "soft duck: the session end undoes it (never across sessions)");
    CHECK(!hau_ducks(fd), "soft duck: the session end: no unduck to the HMI for a soft duck");
    { /* a new HMI session while a duck is in force: the duck of the old one is undone on the path it took */
        char got[128];
        m.cb.session_start(m.cb.ctx, &ss);
        sd_music(&m, &ss, fd, 1);
        m.sduck_lines = 0;
        media_phone_command(&m, &ss, "duckAudio", &dd, bp_root(&dd));
        CHECK(m.sduck_on && m.duck_path == MEDIA_DUCK_SOFT, "soft duck: ducked before the new session");
        m.cb.session_start(m.cb.ctx, &other);
        CHECK(!m.sduck_on && m.duck_path == MEDIA_DUCK_NONE && log_has("unduck soft (safety: new session)") && !hau_ducks(fd),
              "soft duck: a new session undoes the old soft duck (gain back to unity, nothing to the HMI)");
        m.cb.session_start(m.cb.ctx, &ss);
        sd_music(&m, &ss, fd, 0);
        media_phone_command(&m, &ss, "duckAudio", &dd, bp_root(&dd));
        CHECK(m.hau.ducked && m.duck_path == MEDIA_DUCK_FACTORY && !m.sduck_on, "factory duck (the car's own source) before the new session");
        hau_drain(fd);
        m.cb.session_start(m.cb.ctx, &other);
        CHECK(!m.hau.ducked && m.duck_path == MEDIA_DUCK_NONE && !hau_recv(fd, got, sizeof got) && strstr(got, " unduck ") &&
                  log_has("new session"),
              "factory duck: a new session sends our unduck to the HMI (%s)", got);
        m.cb.session_end(m.cb.ctx, &other);
    }
    m.cb.session_start(m.cb.ctx, &ss);
    sd_music(&m, &ss, fd, 1);
    m.sduck_lines = 0;
    media_phone_command(&m, &ss, "duckAudio", &dd, bp_root(&dd));
    /* the log is bounded: a burst of commands */
    m.sduck_win_end_ms = ap_now_ns() / 1000000u + 10000u; /* a window just opened */
    m.sduck_lines = 0;
    m.sduck_quiet = 0;
    {
        int k;
        for (k = 0; k < 20; k++)
            media_phone_command(&m, &ss, k & 1 ? "unduckAudio" : "duckAudio", &dd, bp_root(&dd));
    }
    CHECK(m.sduck_lines == 20 && m.sduck_quiet == 12, "soft duck: 8 lines per 10 s, the rest counted (%u)", m.sduck_quiet);
    m.sduck_win_end_ms = 1; /* the window ended long ago */
    media_phone_command(&m, &ss, "duckAudio", &dd, bp_root(&dd));
    CHECK(m.sduck_quiet == 0 && log_has("(12 soft duck lines left out before)"), "soft duck: the next window names what was left out");
    m.sduck_lines = 0;
    media_shutdown(&m, "test shutdown");
    CHECK(!m.sduck_on && log_has("unduck soft (safety: test shutdown)") && !hau_ducks(fd), "soft duck: the media shutdown undoes it");
    media_free(&m);

    /* off: duck_mode = off, or the old duck_relay = no (wins over duck_mode) */
    media_conf(&c, "sduck2");
    strcpy(c.video_backend, "none");
    c.hmi_audio_port = port;
    strcpy(c.duck_mode, "factory");
    c.duck_relay = 0;
    CHECK(media_init(&m, &c, err, sizeof err) == 0 && m.duck_mode == AP_DUCK_OFF && !m.hau.duck_relay &&
              log_has("ducking: off (duck_relay = no)"),
          "duck_relay = no: off, whatever duck_mode says (%s)", err);
    memset(&ss, 0, sizeof ss);
    m.cb.session_start(m.cb.ctx, &ss);
    while (!hau_none(fd))
        hau_recv(fd, cmd, sizeof cmd);
    media_phone_command(&m, &ss, "duckAudio", &dd, bp_root(&dd));
    t.m = &m;
    CHECK(!m.sduck_on && !m.hau.ducked && !hau_ducks(fd) && strstr(SRUN("status"), " duck=off ducked=off") != NULL,
          "off: only logged (%s)", reply);
    media_free(&m);
#undef SRUN
    close(fd);
}

/* duck_mode = soft, the choice per prompt: CarPlay music plays -> soft only; the car's own source -> the factory relay (v2.2.2);
   each prompt undone on the path it started with */
static void softduck_mixed_tests(void)
{
    static ap_conf c;
    static ap_media m;
    static ap_ctl t;
    static ap_session ss, other;
    ap_stream st;
    bp_doc dd, ud;
    uint8_t db[256], ub[256];
    uint16_t port = 0;
    int fd = net_udp_bind("127.0.0.1", 0, &port);
    char err[120], cmd[64], reply[512];
#define MRUN(s) (snprintf(cmd, sizeof cmd, "%s", s), ctl_exec(&t, cmd, reply, sizeof reply))
#define DUCK(sess) (m.sduck_lines = 0, media_phone_command(&m, (sess), "duckAudio", &dd, bp_root(&dd)))
#define UNDUCK(sess) (m.sduck_lines = 0, media_phone_command(&m, (sess), "unduckAudio", &ud, bp_root(&ud)))
    CHECK(fd >= 0 && port, "mixed duck: a loopback port for the fake HMI package");
    media_conf(&c, "sdmix");
    strcpy(c.video_backend, "none");
    c.hmi_audio_port = port;
    CHECK(media_init(&m, &c, err, sizeof err) == 0 && m.duck_mode == AP_DUCK_SOFT, "mixed duck: soft mode (%s)", err);
    memset(&t, 0, sizeof t);
    t.c = &c;
    t.m = &m;
    memset(&ss, 0, sizeof ss);
    memset(&other, 0, sizeof other);
    m.cb.session_start(m.cb.ctx, &ss);
    hau_drain(fd);
    CHECK(!duck_doc(&dd, db, sizeof db, 500, 0.2, 0, 0) && !duck_doc(&ud, ub, sizeof ub, 300, NOVOL, 0, 0), "mixed duck: plists");
    memset(&st, 0, sizeof st);
    st.type = AP_ST_ALT_AUDIO;

    /* no music stream: the factory relay, as v2.2.2 */
    DUCK(&ss);
    CHECK(hau_ducks(fd) == 1 && strstr(g_last_duck, " duck 500 0.200\n") && m.hau.ducked && !m.sduck_on && m.duck_path == MEDIA_DUCK_FACTORY &&
              log_has("duck factory (car source): 500 0.200 to the HMI (no CarPlay music stream)"),
          "mixed: no CarPlay music stream: the factory duck to the HMI (%s)", g_last_duck);
    CHECK(strstr(MRUN("status"), " duck=soft ducked=on duckpath=factory") != NULL, "mixed: status duckpath=factory (%s)", reply);
    UNDUCK(&ss);
    CHECK(hau_ducks(fd) == 1 && strstr(g_last_duck, " unduck 300\n") && !m.hau.ducked && m.duck_path == MEDIA_DUCK_NONE &&
              log_has("unduck factory (car source): 300 to the HMI"),
          "mixed: its unduck to the HMI (%s)", g_last_duck);
    CHECK(strstr(MRUN("status"), " ducked=off duckpath=factory") != NULL, "mixed: status keeps the last path (%s)", reply);
    UNDUCK(&ss);
    CHECK(!hau_ducks(fd) && log_has("unduck over 300 ms: no duck in force, nothing to do"), "mixed: unduck without a duck: nothing");

    /* CarPlay music plays: soft only */
    sd_music(&m, &ss, fd, 1);
    DUCK(&ss);
    CHECK(!hau_ducks(fd) && !m.hau.ducked && m.sduck_on && m.duck_path == MEDIA_DUCK_SOFT, "mixed: CarPlay music: soft only, no datagram");
    UNDUCK(&ss);
    CHECK(!hau_ducks(fd) && !m.sduck_on && m.duck_path == MEDIA_DUCK_NONE, "mixed: CarPlay music: soft unduck, no datagram");

    /* music open, but not CarPlay's main audio: grant none, or the phone's modes say the car */
    hmi_audio_granted(&m.hau, "none", "2");
    DUCK(&ss);
    CHECK(hau_ducks(fd) == 1 && strstr(g_last_duck, " duck 500 ") && !m.sduck_on && m.duck_path == MEDIA_DUCK_FACTORY &&
              log_has("(the HMI's audio grant is not media)"),
          "mixed: music open, grant none: factory (%s)", g_last_duck);
    UNDUCK(&ss);
    CHECK(hau_ducks(fd) == 1 && strstr(g_last_duck, " unduck 300\n"), "mixed: grant none: factory unduck");
    hmi_audio_granted(&m.hau, "phone", "3");
    DUCK(&ss);
    CHECK(hau_ducks(fd) == 1 && !m.sduck_on, "mixed: music open, grant phone (a call holds main audio): factory");
    UNDUCK(&ss);
    hau_drain(fd);
    hmi_audio_granted(&m.hau, "media", "4");
    m.modes.audio = MODE_CAR;
    DUCK(&ss);
    CHECK(hau_ducks(fd) == 1 && !m.sduck_on && log_has("(main audio at the car (phone's modes))"),
          "mixed: grant media but the phone's modes say audio=car: factory");
    UNDUCK(&ss);
    hau_drain(fd);
    m.modes.audio = MODE_PHONE;
    DUCK(&ss);
    CHECK(!hau_ducks(fd) && m.sduck_on, "mixed: audio=phone, grant media, music: soft");
    UNDUCK(&ss);
    /* a music stream of another session does not count */
    sd_music(&m, &ss, fd, 0);
    sd_music(&m, &other, fd, 1);
    DUCK(&ss);
    CHECK(hau_ducks(fd) == 1 && !m.sduck_on, "mixed: music only of a session the HMI does not follow: factory");
    UNDUCK(&ss);
    sd_music(&m, &other, fd, 0);

    /* the path is kept for the whole prompt: music starts during a factory duck */
    DUCK(&ss);
    CHECK(hau_ducks(fd) == 1 && m.duck_path == MEDIA_DUCK_FACTORY, "switch: factory duck without music");
    sd_music(&m, &ss, fd, 1);
    DUCK(&ss);
    CHECK(hau_ducks(fd) == 1 && strstr(g_last_duck, " duck 500 ") && !m.sduck_on && m.duck_path == MEDIA_DUCK_FACTORY &&
              log_has("duck factory (car source): 500 0.200 to the HMI (again while ducked)"),
          "switch: music started mid-prompt: the duck again stays factory");
    UNDUCK(&ss);
    CHECK(hau_ducks(fd) == 1 && strstr(g_last_duck, " unduck 300\n") && !m.sduck_on && m.duck_path == MEDIA_DUCK_NONE,
          "switch: its unduck goes to the HMI, the music gain untouched");
    /* ... and music stops during a soft duck */
    DUCK(&ss);
    CHECK(!hau_ducks(fd) && m.duck_path == MEDIA_DUCK_SOFT, "switch: soft duck with music");
    sd_music(&m, &ss, fd, 0);
    DUCK(&ss);
    CHECK(!hau_ducks(fd) && m.sduck_on && m.duck_path == MEDIA_DUCK_SOFT, "switch: music stopped mid-prompt: the duck again stays soft");
    UNDUCK(&ss);
    CHECK(!hau_ducks(fd) && !m.sduck_on && !m.hau.ducked && m.duck_path == MEDIA_DUCK_NONE, "switch: the soft unduck, nothing to the HMI");
    DUCK(&ss);
    CHECK(hau_ducks(fd) == 1 && m.duck_path == MEDIA_DUCK_FACTORY, "switch: the next prompt chooses again (no music: factory)");
    UNDUCK(&ss);
    hau_drain(fd);

    /* safety ways back, per path */
    DUCK(&ss);
    hau_drain(fd);
    m.cb.stream_teardown(m.cb.ctx, &other, &st);
    CHECK(!hau_ducks(fd) && m.hau.ducked, "safety: factory: 101 teardown of another session: nothing");
    m.cb.stream_teardown(m.cb.ctx, &ss, &st);
    CHECK(hau_ducks(fd) == 1 && strstr(g_last_duck, " unduck 500\n") && !m.hau.ducked && !m.sduck_on && m.duck_path == MEDIA_DUCK_NONE,
          "safety: factory: 101 teardown: our unduck with the duck's ms (%s)", g_last_duck);
    sd_music(&m, &ss, fd, 1);
    DUCK(&ss);
    m.cb.stream_teardown(m.cb.ctx, &ss, &st);
    CHECK(!hau_ducks(fd) && !m.sduck_on && m.duck_path == MEDIA_DUCK_NONE && log_has("unduck soft (safety: stream 101 teardown)"),
          "safety: soft: 101 teardown: the gain back, nothing to the HMI");
    sd_music(&m, &ss, fd, 0);
    {
        uint64_t round_ns = ap_now_ns() - 2000000ull; /* the round clock before the duck (#11, see the soft case) */
        int before = log_count("no unduck within");
        DUCK(&ss);
        media_tick(&m, round_ns);
        CHECK(m.hau.ducked && m.duck_path == MEDIA_DUCK_FACTORY && log_count("no unduck within") == before,
              "safety: factory: a tick with the round's clock taken before the duck keeps the duck (no wrap)");
    }
    hau_drain(fd);
    {
        int to = media_timeout_ms(&m, ap_now_ns());
        CHECK(to >= 0 && to <= 500, "safety: factory: the loop wakes for the duck_soft_max_ms timer (%d)", to);
    }
    media_tick(&m, ap_now_ns() + 19000000000ull);
    CHECK(!hau_ducks(fd) && m.hau.ducked, "safety: factory: still ducked 19 s later");
    media_tick(&m, ap_now_ns() + 20100000000ull);
    CHECK(hau_ducks(fd) == 1 && strstr(g_last_duck, " unduck 500\n") && !m.hau.ducked && m.duck_path == MEDIA_DUCK_NONE &&
              log_has("hmi audio: unduck 500") && log_has("no unduck within 20000 ms"),
          "safety: factory: no unduck within duck_soft_max_ms: our unduck to the HMI");
    DUCK(&ss);
    hau_drain(fd);
    m.cb.session_end(m.cb.ctx, &other);
    CHECK(!hau_ducks(fd) && m.hau.ducked, "safety: factory: another session's end: nothing");
    m.cb.session_end(m.cb.ctx, &ss);
    CHECK(hau_ducks(fd) == 1 && strstr(g_last_duck, " unduck 500\n") && m.duck_path == MEDIA_DUCK_NONE &&
              strstr(MRUN("status"), " ducked=off") != NULL,
          "safety: factory: the session end: our unduck");
    m.cb.session_start(m.cb.ctx, &ss);
    hau_drain(fd);
    DUCK(&ss);
    hau_drain(fd);
    media_shutdown(&m, "mix shutdown");
    CHECK(hau_ducks(fd) == 1 && strstr(g_last_duck, " unduck 500\n") && !m.hau.ducked && m.duck_path == MEDIA_DUCK_NONE && !m.sduck_on,
          "safety: factory: the media shutdown: our unduck, no soft line");
    media_free(&m);
#undef MRUN
#undef DUCK
#undef UNDUCK
    close(fd);
}

/* the audio thread: only the music streams get the gain stage; a music stream opened during a duck starts lowered */
static void softduck_audio_tests(void)
{
    static ap_conf c;
    static ap_media m;
    static ap_session ss;
    static const struct { unsigned type; const char *at; unsigned long long fmt; unsigned spf; int music; } S[] = {
        {AP_ST_MAIN_HIGH_AUDIO, "media", 0x800000ull, 1024, 1},
        {AP_ST_ALT_AUDIO, "alert", 0x10000000ull, 320, 0},
        {AP_ST_MAIN_AUDIO, "telephony", 0x10000000ull, 320, 0},
    };
    ap_stream st[3];
    bp_doc dd;
    uint8_t db[256];
    char err[120];
    unsigned q = 0;
    size_t i;
    int ok = 1;
    media_conf(&c, "sdaud");
    strcpy(c.video_backend, "none");
    strcpy(c.audio_sink, "wav");
    snprintf(c.audio_wav_dir, sizeof c.audio_wav_dir, "%s", g_dir);
    CHECK(media_init(&m, &c, err, sizeof err) == 0 && m.aw.started, "soft duck audio: media with the audio thread (%s)", err);
    memset(&ss, 0, sizeof ss);
    ss.peer_ip = 0x7f000001u;
    m.cb.session_start(m.cb.ctx, &ss);
    for (i = 0; i < 3; i++) {
        memset(&st[i], 0, sizeof st[i]);
        st[i].used = 1;
        st[i].type = S[i].type;
        strcpy(st[i].audio_type, S[i].at);
        st[i].audio_format = S[i].fmt;
        st[i].spf = S[i].spf;
        memcpy(st[i].read_key, KEY, 32);
        st[i].dfd = net_udp_bind("127.0.0.1", 0, NULL);
        m.cb.stream_setup(m.cb.ctx, &ss, &st[i]);
    }
    CHECK(media_settle(&m, 2000) == 0, "soft duck audio: three streams open");
    for (i = 0; i < 3; i++)
        ok &= media_test_audio_gain(&m, S[i].type, &q) == S[i].music && (!S[i].music || q == SD_UNITY);
    CHECK(ok, "soft duck audio: a gain stage on the music (102) only, not on the prompt (101) or the call (100 telephony)");
    hmi_audio_granted(&m.hau, "media", "1"); /* CarPlay music plays: the soft path (softduck_mixed_tests) */
    CHECK(!duck_doc(&dd, db, sizeof db, 400, 0.3, 0, 0), "duck plist");
    media_phone_command(&m, &ss, "duckAudio", &dd, bp_root(&dd));
    CHECK(media_settle(&m, 2000) == 0 && media_test_audio_gain(&m, 102, &q) == 1 && q == 9830 && media_test_audio_gain(&m, 101, &q) == 0,
          "soft duck audio: the duck reaches the music stream (%u)", q);
    m.cb.stream_teardown(m.cb.ctx, &ss, &st[2]);
    close(st[2].dfd);
    strcpy(st[2].audio_type, "media");
    st[2].audio_format = 0x800000ull;
    st[2].spf = 1024;
    st[2].dfd = net_udp_bind("127.0.0.1", 0, NULL);
    m.cb.stream_setup(m.cb.ctx, &ss, &st[2]);
    CHECK(media_settle(&m, 2000) == 0 && media_test_audio_gain(&m, 100, &q) == 1 && q == 9830,
          "soft duck audio: music on 100 opened during the duck starts lowered (%u)", q);
    CHECK(!duck_doc(&dd, db, sizeof db, 300, NOVOL, 0, 0), "unduck plist");
    media_phone_command(&m, &ss, "unduckAudio", &dd, bp_root(&dd));
    CHECK(media_settle(&m, 2000) == 0 && media_test_audio_gain(&m, 102, &q) == 1 && q == SD_UNITY && media_test_audio_gain(&m, 100, &q) == 1 &&
              q == SD_UNITY,
          "soft duck audio: the unduck reaches both music streams");
    for (i = 0; i < 3; i++) {
        m.cb.stream_teardown(m.cb.ctx, &ss, &st[i]);
        close(st[i].dfd);
    }
    m.cb.session_end(m.cb.ctx, &ss);
    media_settle(&m, 2000);
    media_free(&m);
    /* factory: no gain stage at all (the music path is exactly as in v2.2.2) */
    media_conf(&c, "sdaud2");
    strcpy(c.video_backend, "none");
    strcpy(c.audio_sink, "wav");
    snprintf(c.audio_wav_dir, sizeof c.audio_wav_dir, "%s", g_dir);
    strcpy(c.duck_mode, "factory");
    CHECK(media_init(&m, &c, err, sizeof err) == 0, "factory audio: media (%s)", err);
    m.cb.session_start(m.cb.ctx, &ss);
    st[0].dfd = net_udp_bind("127.0.0.1", 0, NULL);
    m.cb.stream_setup(m.cb.ctx, &ss, &st[0]);
    CHECK(media_settle(&m, 2000) == 0 && media_test_audio_gain(&m, 102, &q) == 0, "factory audio: no gain stage on the music");
    m.cb.stream_teardown(m.cb.ctx, &ss, &st[0]);
    close(st[0].dfd);
    m.cb.session_end(m.cb.ctx, &ss);
    media_settle(&m, 2000);
    media_free(&m);
}

/* ---------------- PCM, configuration ---------------- */
static void misc_tests(void)
{
    struct codec_dec_cfg dc;
    codec_dec *dec;
    char err[200];
    int16_t pcm[8];
    const uint8_t be[] = {0x12, 0x34, 0xff, 0xfe, 0x80, 0x00, 0x00, 0x01};
    ap_conf c;
    memset(&dc, 0, sizeof dc);
    dc.codec = AUDIO_CODEC_PCM;
    dc.rate = 48000;
    dc.channels = 2;
    dec = codec_dec_open(&dc, err, sizeof err);
    CHECK(dec && codec_dec_decode(dec, be, sizeof be, pcm, 8) == 2 && pcm[0] == 0x1234 && pcm[1] == -2 && pcm[2] == -32768 && pcm[3] == 1,
          "PCM big endian -> host order, 2 frames");
    CHECK(dec && codec_dec_decode(dec, be, 3, pcm, 8) == -1, "PCM with a partial frame refused");
    codec_dec_close(dec);
    ap_conf_defaults(&c);
    CHECK(ap_conf_validate(&c, err, sizeof err) == 0 && c.ctl_port == 57344 && c.hmi_nudge_port == 57343 && c.video_layer == 59 &&
              !strcmp(c.nvaudio_media, "MPL5") && !strcmp(c.nvaudio_alert, "ANN3") && !strcmp(c.nvaudio_telephony, "TEL2") && !strcmp(c.nvaudio_speech, "ANN4") &&
              !strcmp(c.nvaudio_mic, "MIC2") && !c.video_dmdt,
          "defaults: ctl 57344, nudge 57343, layer 59, MPL5/ANN3/TEL2/ANN4/MIC2, no dmdt (%s)", err);
    CHECK(ap_conf_set(&c, "video_backend", "file", err, sizeof err) == 0 && ap_conf_validate(&c, err, sizeof err) == -1 &&
              strstr(err, "video_file"),
          "file backend needs video_file (%s)", err);
    ap_conf_defaults(&c);
    CHECK(ap_conf_set(&c, "cluster_create_ring", "yes", err, sizeof err) == 0 && ap_conf_validate(&c, err, sizeof err) == -1, "create_ring needs test_hooks");
    ap_conf_defaults(&c);
    CHECK(c.cluster_retake_ms == 1000 && c.cluster_owner_idle_ms == 30000, "cluster defaults: retake 1000 ms, owner idle 30000 ms");
    CHECK(ap_conf_set(&c, "cluster_retake_ms", "0", err, sizeof err) == -1 && ap_conf_set(&c, "cluster_retake_ms", "199", err, sizeof err) == -1
              && ap_conf_set(&c, "cluster_retake_ms", "200", err, sizeof err) == 0 && c.cluster_retake_ms == 200,
          "cluster_retake_ms below 200 refused, 200 taken");
    CHECK(ap_conf_set(&c, "cluster_owner_idle_ms", "199", err, sizeof err) == -1 && ap_conf_set(&c, "cluster_owner_idle_ms", "3000", err, sizeof err) == 0
              && c.cluster_owner_idle_ms == 3000, "cluster_owner_idle_ms range");
    ap_conf_defaults(&c);
    c.ctl_port = c.hmi_nudge_port;
    CHECK(ap_conf_validate(&c, err, sizeof err) == -1, "ctl_port = hmi_nudge_port refused");
    ap_conf_defaults(&c);
    CHECK(c.hmi_audio_port == 57345, "default hmi_audio_port 57345");
    CHECK(c.duck_relay == 1 && ap_conf_set(&c, "duck_relay", "no", err, sizeof err) == 0 && c.duck_relay == 0 &&
              ap_conf_set(&c, "duck_relay", "maybe", err, sizeof err) == -1,
          "duck_relay: default yes, no taken, a bad value refused");
    ap_conf_defaults(&c);
    CHECK(!strcmp(c.duck_mode, "soft") && c.duck_soft_level == 25 && c.duck_soft_max_ms == 20000 && ap_conf_duck_mode(&c) == AP_DUCK_SOFT,
          "duck_mode: default soft, level 25 %%, safety 20000 ms");
    CHECK(ap_conf_set(&c, "duck_mode", "factory", err, sizeof err) == 0 && ap_conf_validate(&c, err, sizeof err) == 0 &&
              ap_conf_duck_mode(&c) == AP_DUCK_FACTORY && !strcmp(ap_duck_mode_name(ap_conf_duck_mode(&c)), "factory"),
          "duck_mode factory");
    CHECK(ap_conf_set(&c, "duck_mode", "off", err, sizeof err) == 0 && ap_conf_validate(&c, err, sizeof err) == 0 &&
              ap_conf_duck_mode(&c) == AP_DUCK_OFF, "duck_mode off");
    CHECK(ap_conf_set(&c, "duck_mode", "loud", err, sizeof err) == 0 && ap_conf_validate(&c, err, sizeof err) == -1 &&
              strstr(err, "duck_mode") != NULL, "duck_mode: a bad value refused (%s)", err);
    ap_conf_defaults(&c);
    CHECK(ap_conf_set(&c, "duck_relay", "no", err, sizeof err) == 0 && ap_conf_duck_mode(&c) == AP_DUCK_OFF &&
              ap_conf_set(&c, "duck_mode", "factory", err, sizeof err) == 0 && ap_conf_duck_mode(&c) == AP_DUCK_OFF &&
              ap_conf_set(&c, "duck_relay", "yes", err, sizeof err) == 0 && ap_conf_duck_mode(&c) == AP_DUCK_FACTORY,
          "duck_relay = no wins (off) over any duck_mode; yes leaves it to duck_mode");
    CHECK(ap_conf_set(&c, "duck_soft_level", "4", err, sizeof err) == -1 && ap_conf_set(&c, "duck_soft_level", "101", err, sizeof err) == -1 &&
              ap_conf_set(&c, "duck_soft_level", "40", err, sizeof err) == 0 && c.duck_soft_level == 40 &&
              ap_conf_set(&c, "duck_soft_max_ms", "999", err, sizeof err) == -1 && ap_conf_set(&c, "duck_soft_max_ms", "5000", err, sizeof err) == 0 &&
              c.duck_soft_max_ms == 5000,
          "duck_soft_level 5..100, duck_soft_max_ms 1000..600000");
    ap_conf_defaults(&c);
    c.duck_relay = 1;
    c.hmi_audio_port = c.ctl_port;
    CHECK(ap_conf_validate(&c, err, sizeof err) == -1, "hmi_audio_port = ctl_port refused");
    ap_conf_defaults(&c);
    CHECK(ap_conf_set(&c, "audio_sink", "alsa", err, sizeof err) == 0 && ap_conf_validate(&c, err, sizeof err) == -1, "unknown audio_sink");
    ap_conf_defaults(&c);
    CHECK(ap_conf_set(&c, "hmi_refresh_ms", "6000", err, sizeof err) == -1, "hmi_refresh_ms above 5000 refused");
    CHECK(ap_conf_set(&c, "mic_wav", "relative.wav", err, sizeof err) == 0 && ap_conf_validate(&c, err, sizeof err) == -1, "relative path refused");
    ap_conf_defaults(&c);
    CHECK(c.prio_main == 13 && c.prio_video == 0 && c.prio_audio_writer == 18 && c.prio_audio_reader == 18 && c.prio_audio == 18 &&
              c.prio_video_thread == 13 && c.prio_cluster == 13,
          "priority defaults (owner, 2026-11-22): loop, video thread and cluster thread 13; audio thread, nvaudio writer and "
          "microphone reader 18 (review A-K2)");
    CHECK(c.video_queue_kb == 512 && c.cluster_queue_kb == 128 && c.queue_max_age_ms == 250 && c.thread_stack_kb == 256 &&
              c.thread_stuck_s == 5 && c.thread_stuck_exit_s == 10,
          "thread defaults: queues 512/128 KB, data older than 250 ms dropped, stack 256 KB, stuck 5 s, restart 10 s later");
    CHECK(ap_conf_set(&c, "thread_stack_kb", "32", err, sizeof err) == -1 && ap_conf_set(&c, "thread_stack_kb", "8192", err, sizeof err) == -1 &&
              ap_conf_set(&c, "thread_stack_kb", "512", err, sizeof err) == 0 && c.thread_stack_kb == 512 &&
              ap_conf_set(&c, "queue_max_age_ms", "0", err, sizeof err) == 0 && ap_conf_set(&c, "video_queue_kb", "128", err, sizeof err) == 0 &&
              ap_conf_set(&c, "cluster_queue_kb", "32", err, sizeof err) == 0 && ap_conf_set(&c, "thread_stuck_exit_s", "0", err, sizeof err) == -1,
          "thread_stack_kb 64..4096, queue_max_age_ms 0 = off, queues down to 128 / 32 KB, thread_stuck_exit_s at least 1");
    ap_conf_defaults(&c);
    CHECK(ap_conf_set(&c, "test_stall_ms", "100", err, sizeof err) == 0 && ap_conf_validate(&c, err, sizeof err) == -1 &&
              strstr(err, "test_hooks"), "test_stall_ms needs test_hooks (%s)", err);
    ap_conf_defaults(&c);
    CHECK(!strcmp(c.audio_sink, "none") && !strcmp(c.mic_source, "none"), "audio defaults: sink none, microphone none (review A-K2)");
    CHECK(ap_conf_set(&c, "prio_main", "0", err, sizeof err) == 0 && c.prio_main == 0 && ap_conf_set(&c, "prio_video", "63", err, sizeof err) == 0 &&
              c.prio_video == 63 && ap_conf_set(&c, "prio_audio_writer", "0", err, sizeof err) == 0 &&
              ap_conf_set(&c, "prio_audio_reader", "21", err, sizeof err) == 0 && c.prio_audio_reader == 21,
          "priorities 0 (unchanged) and up to 63 accepted");
    CHECK(ap_conf_set(&c, "prio_main", "64", err, sizeof err) == -1 && ap_conf_set(&c, "prio_video", "64", err, sizeof err) == -1 &&
              ap_conf_set(&c, "prio_audio_writer", "64", err, sizeof err) == -1 && ap_conf_set(&c, "prio_audio_reader", "-1", err, sizeof err) == -1 &&
              c.prio_video == 63,
          "priority 64 (or negative) refused (%s)", err);
    ap_conf_defaults(&c);
    CHECK(!strcmp(c.hmi_hint_path, "/ramdisk/wlcp/hmi-hint") && ap_conf_set(&c, "hmi_hint_path", "", err, sizeof err) == 0 &&
              ap_conf_validate(&c, err, sizeof err) == 0,
          "hmi_hint_path default /ramdisk/wlcp/hmi-hint, empty = off");
    CHECK(ap_conf_set(&c, "hmi_hint_path", "hint", err, sizeof err) == 0 && ap_conf_validate(&c, err, sizeof err) == -1, "relative hint path refused");
}

/* ---------------- thread priorities (prio.h, media.h): the loop at prio_main, each media thread sets its own ---------------- */
static unsigned g_prio_calls[8], g_prio_n;
static int g_prio_ret, g_prio_errno;
static int prio_rec(void *ctx, unsigned prio, int *errnum)
{
    (void)ctx;
    if (g_prio_n < 8)
        g_prio_calls[g_prio_n] = prio;
    g_prio_n++;
    *errnum = g_prio_errno;
    return g_prio_ret;
}
static pthread_mutex_t g_prio_mx = PTHREAD_MUTEX_INITIALIZER;
static int prio_thread_rec(unsigned prio, int *errnum) /* called on the media threads */
{
    int r;
    pthread_mutex_lock(&g_prio_mx);
    r = prio_rec(NULL, prio, errnum);
    pthread_mutex_unlock(&g_prio_mx);
    return r;
}
static int vpub_active(ap_media *m)
{
    int a;
    mw_lock(&m->vw);
    a = m->vpub.active;
    mw_unlock(&m->vw);
    return a;
}

static void prio_tests(void)
{
    ap_conf c;
    static ap_media m;
    ap_session ss;
    ap_stream st;
    char err[200], lp[600], *t;
    int e = -5;
    CHECK(ap_loop_prio_wanted(10, 17, 0, 0) == 10 && ap_loop_prio_wanted(10, 17, 0, 1) == 17 && ap_loop_prio_wanted(10, 0, 0, 1) == 10 &&
              ap_loop_prio_wanted(0, 17, 12, 0) == 12 && ap_loop_prio_wanted(0, 17, 12, 1) == 17 && ap_loop_prio_wanted(0, 0, 0, 1) == 0 &&
              ap_loop_prio_wanted(0, 17, 0, 0) == 0,
          "wanted loop priority: video while 110 is connected, else main; 0 falls back (main -> start value)");
    CHECK(ap_prio_set_self(0, &e) == AP_PRIO_NONE && e == 0 && ap_prio_set_self(17, &e) == AP_PRIO_IGNORED && ap_prio_get_self() == 0,
          "host: a request is ignored, nothing is set");
    CHECK(nvaudio_thread_prio(0, &e) == NVA_PRIO_NONE && nvaudio_thread_prio(18, &e) == NVA_PRIO_IGNORED && e == 0,
          "audio threads on the host: ignored");
    ap_conf_defaults(&c);
    c.prio_main = 10;
    c.prio_video = 17;
    c.prio_audio_writer = c.prio_audio_reader = 18;
    c.prio_video_thread = 16;
    c.prio_cluster = 14;
    c.prio_audio = 22;
    strcpy(c.video_backend, "file");
    snprintf(c.video_file, sizeof c.video_file, "%s/prio.h264", g_dir);
    strcpy(c.audio_sink, "wav");
    snprintf(c.audio_wav_dir, sizeof c.audio_wav_dir, "%s", g_dir);
    c.cluster_enable = 0;
    c.hmi_audio_port = 0;
    c.hmi_hint_path[0] = 0;
    c.stats_log_path[0] = 0;
    snprintf(c.hmi_session_path, sizeof c.hmi_session_path, "%s/priohmi/session", g_dir);
    snprintf(c.hmi_request_path, sizeof c.hmi_request_path, "%s/priohmi/request", g_dir);
    g_prio_n = 0;
    g_prio_ret = AP_PRIO_SET;
    g_prio_errno = 0;
    media_test_set_prio = prio_thread_rec;
    CHECK(media_init(&m, &c, err, sizeof err) == 0, "media_init with the file backend (%s)", err);
    CHECK(media_settle(&m, 2000) == 0 && m.vw.started && m.aw.started && !m.cw.started, "video and audio threads run, no cluster thread");
    {
        int k, seen16 = 0, seen22 = 0;
        for (k = 0; k < (int)g_prio_n && k < 8; k++) {
            seen16 |= g_prio_calls[k] == 16;
            seen22 |= g_prio_calls[k] == 22;
        }
        CHECK(g_prio_n == 2 && seen16 && seen22 && mw_prio(&m.vw, &e) == AP_PRIO_SET && mw_prio(&m.aw, &e) == AP_PRIO_SET,
              "each thread set its own priority at start: video 16, audio 22 (%u calls)", g_prio_n);
    }
    snprintf(lp, sizeof lp, "%s/media.log", g_dir);
    t = log_text(lp);
    CHECK(t && strstr(t, "thread priorities ignored on this system (prio_main 10, prio_video 0, prio_audio_writer 18, prio_audio_reader 18)") &&
              strstr(t, "media threads: video on (priority 16), cluster off (14), audio on (22; nvaudio writer 18, microphone reader 18)") && strstr(t, "(prio_video is no longer used)"),
          "host: the loop's line and the threads' line at start");
    CHECK(m.lp.status == AP_PRIO_IGNORED && m.lp.changes == 0, "host: the loop's own request ignored");
    free(t);
    m.lp.set = prio_rec;
    g_prio_n = 0;
    memset(&ss, 0, sizeof ss);
    memset(&st, 0, sizeof st);
    st.type = AP_ST_MAIN_SCREEN;
    memcpy(st.read_key, KEY, 32);
    m.cb.stream_connected(m.cb.ctx, &ss, &st);
    CHECK(media_settle(&m, 2000) == 0 && m.video_on && vpub_active(&m), "110 connected: the video thread has the stream");
    m.cb.stream_teardown(m.cb.ctx, &ss, &st);
    CHECK(media_settle(&m, 2000) == 0 && !m.video_on && !vpub_active(&m) && g_prio_n == 0,
          "110 teardown: stream ended on the thread; the loop's priority is never moved (prio_main only)");
    media_test_set_prio = NULL;
    media_free(&m);
    /* a refused priority: the thread runs all the same, its outcome is kept */
    g_prio_ret = AP_PRIO_FAILED;
    g_prio_errno = EPERM;
    media_test_set_prio = prio_thread_rec;
    CHECK(media_init(&m, &c, err, sizeof err) == 0 && media_settle(&m, 2000) == 0 && mw_prio(&m.vw, &e) == AP_PRIO_FAILED && e == EPERM,
          "a refused thread priority: recorded with its errno, the thread runs");
    m.cb.stream_connected(m.cb.ctx, &ss, &st);
    CHECK(media_settle(&m, 2000) == 0 && vpub_active(&m), "and takes the stream");
    media_test_set_prio = NULL;
    media_free(&m);
}


/* ---------------- the media threads (mworker.h, media.h), the tuning overlay, the statistics log, tlog ---------------- */
static pthread_mutex_t g_mwt_mx = PTHREAD_MUTEX_INITIALIZER;
static int g_mwt_gate, g_mwt_wakes;
static int g_mwt_seen[64], g_mwt_nseen;
static void mwt_item(void *ctx, mw_item *it, uint64_t now)
{
    (void)ctx;
    (void)now;
    pthread_mutex_lock(&g_mwt_mx);
    if (g_mwt_nseen < 64)
        g_mwt_seen[g_mwt_nseen++] = (int)it->arg;
    pthread_mutex_unlock(&g_mwt_mx);
    for (;;) { /* held while the gate is closed */
        int open;
        struct timespec ts = {0, 1000000L};
        pthread_mutex_lock(&g_mwt_mx);
        open = g_mwt_gate;
        pthread_mutex_unlock(&g_mwt_mx);
        if (open)
            break;
        nanosleep(&ts, NULL);
    }
}
static void mwt_wake(void *ctx)
{
    (void)ctx;
    pthread_mutex_lock(&g_mwt_mx);
    g_mwt_wakes++;
    pthread_mutex_unlock(&g_mwt_mx);
}
static void mwt_gate(int open)
{
    pthread_mutex_lock(&g_mwt_mx);
    g_mwt_gate = open;
    if (!open)
        g_mwt_nseen = 0;
    pthread_mutex_unlock(&g_mwt_mx);
}
static int mwt_get(int *seen, int cap)
{
    int n, i;
    pthread_mutex_lock(&g_mwt_mx);
    n = g_mwt_nseen;
    for (i = 0; i < n && i < cap; i++)
        seen[i] = g_mwt_seen[i];
    pthread_mutex_unlock(&g_mwt_mx);
    return n;
}
static int mwt_wait_busy(mworker *w)
{
    int i;
    for (i = 0; i < 2000; i++) {
        struct timespec ts = {0, 1000000L};
        if (mw_busy_ns(w, ap_now_ns()))
            return 1;
        nanosleep(&ts, NULL);
    }
    return 0;
}
static int mwt_wait_idle(mworker *w)
{
    int i;
    for (i = 0; i < 3000; i++) {
        struct timespec ts = {0, 1000000L};
        int idle;
        mw_lock(w);
        idle = !w->head && !w->busy_since_ns;
        mw_unlock(w);
        if (idle)
            return 1;
        nanosleep(&ts, NULL);
    }
    return 0;
}

/* F: a due tick runs between two items */
static mworker *g_f_w;
static int g_f_busy_ticks;
static pthread_mutex_t g_f_mx = PTHREAD_MUTEX_INITIALIZER;
static void f_item(void *ctx, mw_item *it, uint64_t now)
{
    (void)ctx;
    (void)it;
    (void)now;
    nva_sleep_ms(2);
}
static int f_tick(void *ctx, uint64_t now)
{
    (void)ctx;
    (void)now;
    if (mw_queued(g_f_w)) {
        pthread_mutex_lock(&g_f_mx);
        g_f_busy_ticks++;
        pthread_mutex_unlock(&g_f_mx);
    }
    return 5;
}

static void mworker_tests(void)
{
    static mworker w;
    mw_cfg c;
    uint8_t chunk[300];
    int seen[64], n, i, ok;
    size_t bn, bm, im;
    uint64_t wm;
    memset(chunk, 0x5a, sizeof chunk);
    memset(&c, 0, sizeof c);
    c.name = "test";
    c.cap_bytes = 1000;
    c.item = mwt_item;
    c.wake_main = mwt_wake;
    mwt_gate(0);
    CHECK(mw_start(&w, &c) == 0, "worker started");
    /* the bound: data up to the cap, commands always; room again (and the main loop woken) below 3/4 of it */
    CHECK(mw_push(&w, MW_DATA, 0, chunk, sizeof chunk, NULL) == 0 && mwt_wait_busy(&w), "first item taken, held in the step");
    for (i = 1; i <= 4; i++)
        mw_push(&w, MW_DATA, (unsigned)i, chunk, sizeof chunk, NULL);
    CHECK(mw_room(&w) == 0, "4 x 300 bytes queued (cap 1000): no room, the socket is not read");
    CHECK(mw_push(&w, 7, 5, "x", 2, NULL) == 0 && mw_room(&w) == 0, "a command is still queued while full");
    mw_take_queue_max(&w, &bn, &bm, &im, &wm);
    CHECK(bn == 1200 && bm == 1200 && im == 5, "queue numbers: 1200 bytes now and at most, 5 items (%lu %lu %lu)", (unsigned long)bn,
          (unsigned long)bm, (unsigned long)im);
    CHECK(mw_busy_ns(&w, ap_now_ns()) > 0, "the held step shows as busy");
    mwt_gate(1);
    CHECK(mwt_wait_idle(&w) && mw_room(&w) == 1, "drained: room again");
    n = mwt_get(seen, 64);
    ok = n == 6;
    for (i = 0; ok && i < 6; i++)
        ok = seen[i] == i;
    CHECK(ok, "every item once, in queue order, the command after the data queued before it (%d)", n);
    pthread_mutex_lock(&g_mwt_mx);
    i = g_mwt_wakes;
    pthread_mutex_unlock(&g_mwt_mx);
    CHECK(i == 1, "the main loop woken once when room came back (%d)", i);
    CHECK(mw_busy_ns(&w, ap_now_ns()) == 0, "idle: not busy");
    /* a stream end drops the data still queued, the commands stay */
    mwt_gate(0);
    mw_push(&w, MW_DATA, 10, chunk, 10, NULL);
    CHECK(mwt_wait_busy(&w), "held again");
    mw_push(&w, MW_DATA, 11, chunk, 100, NULL);
    mw_push(&w, 7, 12, "end", 4, NULL);
    mw_push(&w, MW_DATA, 13, chunk, 50, NULL);
    mw_push(&w, 8, 14, NULL, 0, NULL);
    CHECK(mw_drop_data(&w) == 150, "data dropped: 150 bytes");
    mwt_gate(1);
    CHECK(mwt_wait_idle(&w), "drained");
    n = mwt_get(seen, 64);
    CHECK(n == 3 && seen[0] == 10 && seen[1] == 12 && seen[2] == 14, "the step in progress, then only the commands (%d)", n);
    /* stop: the queue is worked through first */
    mwt_gate(1);
    mw_push(&w, 7, 20, NULL, 0, NULL);
    mw_push(&w, 7, 21, NULL, 0, NULL);
    CHECK(mw_stop(&w, 2000) == 0, "stopped and joined");
    n = mwt_get(seen, 64);
    CHECK(n == 5 && seen[3] == 20 && seen[4] == 21, "queued commands done before the thread ended");
    CHECK(mw_push(&w, 7, 1, NULL, 0, NULL) == -1 && mw_stop(&w, 10) == 1, "after stop: nothing queued, a second stop is a no-op");
    /* a thread that does not end in time: detached, reported */
    {
        static mworker w2;
        mwt_gate(0);
        CHECK(mw_start(&w2, &c) == 0 && mw_push(&w2, 7, 30, NULL, 0, NULL) == 0 && mwt_wait_busy(&w2), "second worker held");
        CHECK(mw_stop(&w2, 100) == -1 && !w2.started, "not ended within 100 ms: left detached (-1)");
        mwt_gate(1);
        for (i = 0; i < 2000; i++) { /* it ends by itself once free; its struct stays (static) */
            struct timespec ts = {0, 1000000L};
            int d;
            mw_lock(&w2);
            d = w2.done;
            mw_unlock(&w2);
            if (d)
                break;
            nanosleep(&ts, NULL);
        }
        CHECK(i < 2000, "the detached worker ended by itself");
    }
    {
        static mworker w3;
        mw_cfg c3;
        int k, bt;
        memset(&c3, 0, sizeof c3);
        c3.name = "tick";
        c3.item = f_item;
        c3.tick = f_tick;
        c3.stack_kb = 64;
        g_f_w = &w3;
        CHECK(mw_start(&w3, &c3) == 0 && !w3.stack_err, "worker with a 64 KB stack and a 5 ms tick");
        for (k = 0; k < 100; k++)
            mw_push(&w3, 7, (unsigned)k, NULL, 0, NULL);
        CHECK(mwt_wait_idle(&w3), "100 items of 2 ms drained");
        pthread_mutex_lock(&g_f_mx);
        bt = g_f_busy_ticks;
        pthread_mutex_unlock(&g_f_mx);
        CHECK(bt >= 10, "the tick ran between items while the queue was long (%d times)", bt);
        CHECK(mw_stop(&w3, 1000) == 0, "stopped");
    }
}

static ap_session *g_ended[8];
static int g_nended;
static void end_hook(void *ctx, ap_session *ss, const char *why)
{
    (void)ctx;
    (void)why;
    if (g_nended < 8)
        g_ended[g_nended] = ss;
    g_nended++;
}

static void media_conf(ap_conf *c, const char *tag)
{
    ap_conf_defaults(c);
    strcpy(c->video_backend, "file");
    snprintf(c->video_file, sizeof c->video_file, "%s/%s.h264", g_dir, tag);
    strcpy(c->audio_sink, "none");
    c->cluster_enable = 0;
    c->hmi_audio_port = 0;
    c->hmi_hint_path[0] = 0;
    c->stats_log_path[0] = 0;
    c->video_queue_kb = 256;
    c->queue_max_age_ms = 0; /* a slow test decoder must not make pictures stale (stale_tests sets it) */
    c->thread_stuck_s = 2;
    snprintf(c->hmi_session_path, sizeof c->hmi_session_path, "%s/%shmi/session", g_dir, tag);
    snprintf(c->hmi_request_path, sizeof c->hmi_request_path, "%s/%shmi/request", g_dir, tag);
}

static int wake_readable(ap_media *m, int ms)
{
    struct pollfd p;
    p.fd = m->wake[0];
    p.events = POLLIN;
    p.revents = 0;
    return poll(&p, 1, ms) == 1;
}

static void media_thread_tests(void)
{
    static ap_conf c;
    static ap_media m;
    static fsink f;
    static ap_session ss;
    ap_stream st;
    screen_dir d;
    char err[200], lp[600], *t;
    uint8_t *b;
    size_t n, off;
    int i, full = 0;
    unsigned long long dec;
    snprintf(lp, sizeof lp, "%s/media.log", g_dir);
    media_conf(&c, "thr");
    CHECK(media_init(&m, &c, err, sizeof err) == 0 && media_settle(&m, 2000) == 0, "media with the video thread (%s)", err);
    fs_reset(&f);
    m.video.sink = &f.base; /* a recording decoder; the thread has not touched the video state yet */
    m.end_session = end_hook;
    memset(&ss, 0, sizeof ss);
    memset(&st, 0, sizeof st);
    st.type = AP_ST_MAIN_SCREEN;
    memcpy(st.read_key, KEY, 32);

    /* queue bound: a slow decoder fills the queue, the socket is not read any more, the main loop is woken when there is room */
    fs_sleep(20, 0);
    m.cb.stream_connected(m.cb.ctx, &ss, &st);
    screen_dir_init(&d, KEY);
    b = records(&g_s, &d, 0, g_s.n, 1, &n);
    for (off = 0; off < n;) {
        size_t k = n - off < 16384 ? n - off : 16384;
        if (!m.cb.stream_readable(m.cb.ctx, &ss, &st)) {
            full = 1;
            break;
        }
        m.cb.stream_data(m.cb.ctx, &ss, &st, b + off, k);
        off += k;
    }
    {
        size_t qn, qm, qi;
        uint64_t qw;
        mw_take_queue_max(&m.vw, &qn, &qm, &qi, &qw);
        CHECK(full && qm <= 256u * 1024u + 16384u && qm >= 256u * 1024u, "%lu of %lu bytes queued, then the stream not readable (at most %lu)",
              (unsigned long)off, (unsigned long)n, (unsigned long)qm);
    }
    {
        char drain[64];
        while (read(m.wake[0], drain, sizeof drain) > 0)
            ;
    }
    /* the thread may have drained the queue and written its wake byte before the drain above took it: readable already counts */
    CHECK((m.cb.stream_readable(m.cb.ctx, &ss, &st) || wake_readable(&m, 5000)) && m.cb.stream_readable(m.cb.ctx, &ss, &st),
          "the thread woke the main loop: readable again");
    for (; off < n;) {
        size_t k = n - off < 16384 ? n - off : 16384;
        while (!m.cb.stream_readable(m.cb.ctx, &ss, &st))
            wake_readable(&m, 100);
        m.cb.stream_data(m.cb.ctx, &ss, &st, b + off, k);
        off += k;
    }
    fs_sleep(0, 0);
    CHECK(media_settle(&m, 10000) == 0, "all decoded");
    mw_lock(&m.vw);
    dec = m.vpub.st.decoded;
    i = (int)m.vpub.dec_n;
    mw_unlock(&m.vw);
    CHECK(dec == g_s.n && f.frames == g_s.n && i == (int)g_s.n, "every frame decoded through the bounded queue (%llu of %lu)", dec,
          (unsigned long)g_s.n);
    m.cb.stream_teardown(m.cb.ctx, &ss, &st);
    CHECK(media_settle(&m, 2000) == 0 && f.releases == 1, "teardown: decoder released on the thread");
    free(b);

    /* teardown while the thread is in a decode: the queued data goes, the end runs after the step; the session memory may be
       reused at once (the thread holds no session pointer) */
    fs_reset(&f);
    m.video.sink = &f.base;
    for (i = 0; i < 20; i++) {
        size_t k;
        screen_dir_init(&d, KEY);
        b = records(&g_s, &d, 0, 40, 1, &n);
        fs_sleep(3, 0);
        m.cb.stream_connected(m.cb.ctx, &ss, &st);
        for (off = 0; off < n; off += k) {
            k = n - off < 4096 ? n - off : 4096;
            m.cb.stream_data(m.cb.ctx, &ss, &st, b + off, k);
        }
        if (i % 2) { /* half of them: wait until it is in a decode */
            int j;
            for (j = 0; j < 500 && !mw_busy_ns(&m.vw, ap_now_ns()); j++) {
                struct timespec ts = {0, 1000000L};
                nanosleep(&ts, NULL);
            }
        }
        m.cb.stream_teardown(m.cb.ctx, &ss, &st);
        memset(&ss, 0xa5, sizeof ss); /* "freed": a use would show as garbage (and as a race under -fsanitize=thread) */
        memset(&ss, 0, sizeof ss);
        free(b);
    }
    fs_sleep(0, 0);
    CHECK(media_settle(&m, 10000) == 0 && f.releases == 20 && !m.video_on, "20 starts and teardowns mid-decode: 20 releases, nothing left");
    mw_lock(&m.vw);
    i = m.vpub.active;
    mw_unlock(&m.vw);
    CHECK(!i && f.frames < 20 * 40, "no stream active on the thread, queued frames were dropped (%u decoded)", f.frames);

    /* a thread stuck in one step: logged, the session ended through the hook, the loop goes on; it is noticed when it moves again */
    fs_reset(&f);
    m.video.sink = &f.base;
    g_nended = 0;
    fs_sleep(0, 2600);
    screen_dir_init(&d, KEY);
    b = records(&g_s, &d, 0, 3, 1, &n);
    m.cb.stream_connected(m.cb.ctx, &ss, &st);
    m.cb.stream_data(m.cb.ctx, &ss, &st, b, n);
    free(b);
    for (i = 0; i < 80 && !g_nended; i++) {
        struct timespec ts = {0, 50000000L};
        nanosleep(&ts, NULL);
        media_tick(&m, ap_now_ns());
    }
    {
        char st_line[300];
        media_status(&m, st_line, sizeof st_line);
        CHECK(g_nended == 1 && g_ended[0] == &ss && strstr(st_line, "video=stuck"), "stuck video thread: the session ended once (%d), "
              "status says so (%s)", g_nended, st_line);
    }
    m.cb.stream_teardown(m.cb.ctx, &ss, &st); /* what the closed session does */
    for (i = 0; i < 80 && m.stuck_v; i++) {
        struct timespec ts = {0, 50000000L};
        nanosleep(&ts, NULL);
        media_tick(&m, ap_now_ns());
    }
    CHECK(!m.stuck_v && g_nended == 1 && media_settle(&m, 2000) == 0 && f.releases == 1, "it moved again: noticed, the end command done");
    media_tick(&m, ap_now_ns());
    t = log_text(lp);
    CHECK(t && strstr(t, "media: video thread stuck for ") && strstr(t, "1 session(s) ended, new video streams refused") &&
              strstr(t, "media: video thread moves again"),
          "stuck and back in the log");
    free(t);
    media_free(&m);
}

/* ---------------- a test hook on the media threads: one item of a kind sleeps (a stuck or slow step) ---------------- */
static pthread_mutex_t g_hk_mx = PTHREAD_MUTEX_INITIALIZER;
static char g_hk_thread[16];
static int g_hk_kind, g_hk_in;
static unsigned g_hk_ms, g_hk_done;
static void hk_set(const char *thread, int kind, unsigned ms)
{
    pthread_mutex_lock(&g_hk_mx);
    snprintf(g_hk_thread, sizeof g_hk_thread, "%s", thread);
    g_hk_kind = kind;
    g_hk_ms = ms;
    pthread_mutex_unlock(&g_hk_mx);
}
static void hk_item(const char *thread, int kind)
{
    unsigned ms = 0;
    pthread_mutex_lock(&g_hk_mx);
    if (g_hk_ms && kind == g_hk_kind && !strcmp(thread, g_hk_thread)) {
        ms = g_hk_ms;
        g_hk_ms = 0;
        g_hk_in = 1;
    }
    pthread_mutex_unlock(&g_hk_mx);
    if (!ms)
        return;
    nva_sleep_ms(ms);
    pthread_mutex_lock(&g_hk_mx);
    g_hk_in = 0;
    g_hk_done++;
    pthread_mutex_unlock(&g_hk_mx);
}
static int hk_in(void)
{
    int r;
    pthread_mutex_lock(&g_hk_mx);
    r = g_hk_in;
    pthread_mutex_unlock(&g_hk_mx);
    return r;
}
static void hk_wait_out(unsigned ms) /* until the sleeping item is over */
{
    unsigned i;
    for (i = 0; i < ms / 5 && hk_in(); i++)
        nva_sleep_ms(5);
}
/* media_tick every 20 ms until *flag or ms passed; returns *flag */
static int tick_until(ap_media *m, const int *flag, unsigned ms)
{
    unsigned i;
    for (i = 0; i < ms / 20 && !*flag; i++) {
        nva_sleep_ms(20);
        media_tick(m, ap_now_ns());
    }
    return *flag;
}
static uint64_t ms_since(uint64_t t0) { return (ap_now_ns() - t0) / 1000000u; }

/* the audio thread holds a dup of the stream's UDP socket; the ports are fixed: a teardown never waits for the audio thread, a
   SETUP of the same type waits (bounded) until that socket is closed, then the port binds; the thread's counts reach the stream */
static void audio_port_tests(void)
{
    static ap_conf c;
    static ap_media m;
    static ap_session ss;
    ap_stream *st = &ss.st[0];
    char err[200], lp[600], *t;
    uint16_t port = 0;
    int i, ok = 1, fd = net_udp_bind("127.0.0.1", 0, &port);
    uint64_t t0, worst = 0;
    snprintf(lp, sizeof lp, "%s/media.log", g_dir);
    CHECK(fd >= 0, "a free UDP port");
    close(fd);
    media_conf(&c, "aport");
    strcpy(c.video_backend, "none");
    strcpy(c.audio_sink, "wav");
    snprintf(c.audio_wav_dir, sizeof c.audio_wav_dir, "%s", g_dir);
    CHECK(media_init(&m, &c, err, sizeof err) == 0 && m.aw.started, "media with the audio thread (%s)", err);
    memset(&ss, 0, sizeof ss);
    ss.peer_ip = 0x7f000001u;
    media_test_item_hook = hk_item;
    for (i = 0; i < 10 && ok; i++) {
        if (i == 5)
            hk_set("audio", MEDIA_ACMD_CLOSE, 200); /* from here on one close comes late: the teardown does not wait for it */
        if (i) /* what setup.c does between closing the old stream and binding the new one */
            ok = m.cb.stream_accept(m.cb.ctx, &ss, AP_ST_MAIN_HIGH_AUDIO) == 0;
        memset(st, 0, sizeof *st);
        st->used = 1;
        st->type = AP_ST_MAIN_HIGH_AUDIO;
        strcpy(st->audio_type, "media");
        st->audio_format = 0x800000;
        st->spf = 1024;
        memcpy(st->read_key, KEY, 32);
        st->dfd = net_udp_bind("127.0.0.1", port, NULL);
        ok = ok && st->dfd >= 0;
        if (!ok)
            break;
        m.cb.stream_setup(m.cb.ctx, &ss, st);
        ok = m.au[0].used && !m.cb.stream_readable(m.cb.ctx, &ss, st); /* the audio thread reads it, not the loop */
        if (i == 0) { /* H: the audio thread's counts reach the session's stream (stats lines, the close line) */
            int s2 = socket(AF_INET, SOCK_DGRAM, 0), k;
            struct sockaddr_in sa;
            uint8_t junk[50];
            memset(&sa, 0, sizeof sa);
            sa.sin_family = AF_INET;
            sa.sin_port = htons(port);
            sa.sin_addr.s_addr = htonl(0x7f000001u);
            memset(junk, 0x11, sizeof junk);
            for (k = 0; k < 5; k++)
                sendto(s2, junk, sizeof junk, 0, (struct sockaddr *)&sa, sizeof sa);
            close(s2);
            for (k = 0; k < 100 && st->packets < 5; k++) {
                nva_sleep_ms(10);
                media_tick(&m, ap_now_ns());
            }
            m.cb.stream_counts(m.cb.ctx, &ss, st);
            CHECK(st->packets == 5 && st->bytes == 250 && st->first_data_ns, "the audio thread's 5 packets / 250 bytes in the stream's "
                  "counters (%llu / %llu)", (unsigned long long)st->packets, (unsigned long long)st->bytes);
        }
        t0 = ap_now_ns();
        m.cb.stream_teardown(m.cb.ctx, &ss, st);
        if (ap_now_ns() - t0 > worst)
            worst = ap_now_ns() - t0;
        close(st->dfd);
        st->used = 0;
    }
    t0 = ap_now_ns();
    CHECK(ok && m.cb.stream_accept(m.cb.ctx, &ss, AP_ST_MAIN_HIGH_AUDIO) == 0 && (fd = net_udp_bind("127.0.0.1", port, NULL)) >= 0,
          "10 x SETUP / TEARDOWN on one fixed port: bound again after each (%d)", i);
    if (fd >= 0)
        close(fd);
    CHECK(worst < 30000000ull, "a teardown never waits for the audio thread (longest %llu us)", (unsigned long long)(worst / 1000u));
    CHECK(media_settle(&m, 2000) == 0 && !m.art[0] && m.au_fd_closed[2] == 10 && m.au_close_sent[2] == 10 && !m.au_closing,
          "the audio thread closed all ten (socket first, the rest after)");
    t = log_text(lp);
    CHECK(t && !strstr(t, "the fixed port may not bind") && !strstr(t, "may fail to bind"), "no port warning");
    free(t);
    media_test_item_hook = NULL;
    media_free(&m);
}

/* A: a stuck thread on each path. Stage 1: sessions ended, a new SETUP of that type refused at once (503); stage 2 (exit code)
   after thread_stuck_exit_s or at that SETUP; the flag clears only when the stuck step ended */
static void stuck_tests(void)
{
    static ap_conf c;
    static ap_media m;
    static fsink f;
    static ap_session ss, ss2;
    ap_stream st;
    screen_dir d;
    char err[200], lp[600], *t;
    uint8_t *b;
    size_t n;
    uint16_t port = 0;
    int fd;
    snprintf(lp, sizeof lp, "%s/media.log", g_dir);
    media_test_item_hook = hk_item;

    /* video stuck in its end command: no session left (video_ss NULL), the path is refused all the same */
    media_conf(&c, "stkv");
    c.thread_stuck_exit_s = 60;
    CHECK(media_init(&m, &c, err, sizeof err) == 0 && media_settle(&m, 2000) == 0, "media for the video stuck test (%s)", err);
    fs_reset(&f);
    m.video.sink = &f.base;
    m.end_session = end_hook;
    g_nended = 0;
    memset(&ss, 0, sizeof ss);
    memset(&st, 0, sizeof st);
    st.type = AP_ST_MAIN_SCREEN;
    memcpy(st.read_key, KEY, 32);
    hk_set("video", MEDIA_VCMD_END, 3500);
    m.cb.stream_connected(m.cb.ctx, &ss, &st);
    m.cb.stream_teardown(m.cb.ctx, &ss, &st);
    CHECK(!m.video_ss && tick_until(&m, &m.stuck_v, 3000) && g_nended == 0 && !media_exit_code(&m),
          "video stuck in VCMD_END without a session: stage 1, nothing to end, no exit yet");
    CHECK(m.cb.stream_accept(m.cb.ctx, &ss, AP_ST_ALT_AUDIO) == 0, "another path is accepted");
    {
        uint64_t t0 = ap_now_ns();
        CHECK(m.cb.stream_accept(m.cb.ctx, &ss, AP_ST_MAIN_SCREEN) == 503 && ms_since(t0) < 50 && media_exit_code(&m) == MEDIA_EXIT_STUCK,
              "a new SETUP of 110: refused at once (503), stage 2: exit status %d", MEDIA_EXIT_STUCK);
    }
    media_tick(&m, ap_now_ns());
    CHECK(m.stuck_v, "still the same step: still stuck (an idle look alone never clears it)");
    hk_wait_out(4000);
    CHECK(media_settle(&m, 2000) == 0, "the step ended");
    media_tick(&m, ap_now_ns());
    CHECK(!m.stuck_v && f.releases == 1, "the stamp changed: it moves again, the end done");
    t = log_text(lp);
    CHECK(t && strstr(t, "0 session(s) ended, new video streams refused") && strstr(t, "SETUP of stream 110 refused (503): the video thread is stuck") &&
              strstr(t, "airplayd stops (exit status 4)") && strstr(t, "REPLY-blocked"),
          "stuck, refused, stage 2 and the QNX caveat in the log");
    free(t);
    media_free(&m);

    /* audio stuck while a stream holds its fixed port: the session ended; stage 2 by time (thread_stuck_exit_s 1) */
    fd = net_udp_bind("127.0.0.1", 0, &port);
    close(fd);
    media_conf(&c, "stka");
    strcpy(c.video_backend, "none");
    strcpy(c.audio_sink, "wav");
    snprintf(c.audio_wav_dir, sizeof c.audio_wav_dir, "%s", g_dir);
    c.thread_stuck_exit_s = 1;
    CHECK(media_init(&m, &c, err, sizeof err) == 0 && media_settle(&m, 2000) == 0, "media for the audio stuck test (%s)", err);
    m.end_session = end_hook;
    g_nended = 0;
    memset(&ss, 0, sizeof ss);
    memset(&ss2, 0, sizeof ss2);
    ss.peer_ip = ss2.peer_ip = 0x7f000001u;
    memset(&st, 0, sizeof st);
    st.type = AP_ST_MAIN_HIGH_AUDIO;
    strcpy(st.audio_type, "media");
    st.audio_format = 0x800000;
    st.spf = 1024;
    memcpy(st.read_key, KEY, 32);
    st.dfd = net_udp_bind("127.0.0.1", port, NULL);
    m.cb.stream_setup(m.cb.ctx, &ss, &st);
    CHECK(st.dfd >= 0 && media_settle(&m, 2000) == 0 && m.au[0].used, "102 open on its fixed port");
    hk_set("audio", MEDIA_ACMD_OPEN, 5000);
    {
        ap_stream s2 = st;
        int fd2;
        uint16_t p2 = 0;
        fd2 = net_udp_bind("127.0.0.1", 0, &p2);
        s2.type = AP_ST_ALT_AUDIO;
        s2.audio_format = 0x10000000;
        s2.dfd = fd2;
        m.cb.stream_setup(m.cb.ctx, &ss2, &s2);
        CHECK(tick_until(&m, &m.stuck_a, 3000) && g_nended == 2 && !media_exit_code(&m),
              "audio stuck while 102 holds its port: stage 1, both sessions ended (%d)", g_nended);
        {
            int i;
            for (i = 0; i < 100 && !media_exit_code(&m); i++) {
                nva_sleep_ms(20);
                media_tick(&m, ap_now_ns());
            }
        }
        CHECK(media_exit_code(&m) == MEDIA_EXIT_STUCK, "still the same step 1 s later: stage 2 by time");
        CHECK(m.cb.stream_accept(m.cb.ctx, &ss, AP_ST_MAIN_HIGH_AUDIO) == 503, "a new SETUP of 102 refused (503)");
        m.cb.stream_teardown(m.cb.ctx, &ss, &st);
        m.cb.stream_teardown(m.cb.ctx, &ss2, &s2);
        close(fd2);
    }
    close(st.dfd);
    hk_wait_out(6000);
    CHECK(media_settle(&m, 3000) == 0, "the audio thread moved on");
    media_tick(&m, ap_now_ns());
    CHECK(!m.stuck_a && (fd = net_udp_bind("127.0.0.1", port, NULL)) >= 0, "moves again, the port is free");
    if (fd >= 0)
        close(fd);
    t = log_text(lp);
    CHECK(t && strstr(t, "media: audio thread stuck for ") && strstr(t, "the same step 1 s after the first report"), "audio stage 2 in the log");
    free(t);
    media_free(&m);

    /* cluster stuck while it owns the ring: the session ended, 111 refused, stage 2 */
    media_conf(&c, "stkc");
    strcpy(c.video_backend, "none");
    c.cluster_enable = 1;
    c.alt.enable = 1;
    c.test_hooks = 1;
    c.cluster_create_ring = 1;
    c.thread_stuck_exit_s = 60;
    snprintf(c.cluster_src_dir, sizeof c.cluster_src_dir, "%s/stkc-src", g_dir);
    snprintf(c.cluster_ring_path, sizeof c.cluster_ring_path, "%s/stkc-ring.bin", g_dir);
    snprintf(c.cluster_idr_path, sizeof c.cluster_idr_path, "%s/stkc-idr", g_dir);
    mkdir(c.cluster_src_dir, 0700);
    CHECK(media_init(&m, &c, err, sizeof err) == 0 && m.cw.started, "media with the cluster thread (%s)", err);
    m.end_session = end_hook;
    g_nended = 0;
    memset(&ss, 0, sizeof ss);
    memset(&st, 0, sizeof st);
    st.type = AP_ST_ALT_SCREEN;
    memcpy(st.read_key, KEY, 32);
    m.cb.stream_connected(m.cb.ctx, &ss, &st);
    CHECK(media_settle(&m, 2000) == 0, "111 connected");
    {
        int state;
        mw_lock(&m.cw);
        state = m.cpub.state;
        mw_unlock(&m.cw);
        CHECK(state == CPS_ACTIVE, "the cluster thread owns the ring (%s)", cluster_producer_state_name(state));
    }
    hk_set("cluster", MW_DATA, 3500);
    screen_dir_init(&d, KEY);
    b = records(&g_s, &d, 0, 2, 1, &n);
    m.cb.stream_data(m.cb.ctx, &ss, &st, b, n);
    free(b);
    CHECK(tick_until(&m, &m.stuck_c, 3000) && g_nended == 1 && g_ended[0] == &ss, "cluster stuck holding the owner: its session ended");
    CHECK(m.cb.stream_accept(m.cb.ctx, &ss, AP_ST_ALT_SCREEN) == 503 && media_exit_code(&m) == MEDIA_EXIT_STUCK,
          "a new SETUP of 111 refused at once, stage 2");
    m.cb.stream_teardown(m.cb.ctx, &ss, &st);
    hk_wait_out(4000);
    CHECK(media_settle(&m, 2000) == 0, "the cluster thread moved on");
    media_tick(&m, ap_now_ns());
    {
        int on;
        mw_lock(&m.cw);
        on = m.cpub.on;
        mw_unlock(&m.cw);
        CHECK(!m.stuck_c && !on, "moves again, the stream stopped (owner given back)");
    }
    media_free(&m);
    media_test_item_hook = NULL;
}

/* E: queued screen data older than queue_max_age_ms: pictures dropped (stale), a keyframe requested, the next IDR shows again */
static void stale_tests(void)
{
    static ap_conf c;
    static ap_media m;
    static fsink f;
    static ap_session ss;
    ap_stream st;
    screen_dir d;
    char err[200];
    uint8_t *b;
    size_t n, off;
    unsigned long long stale, dec0, dec1;
    int kf;
    media_conf(&c, "stale");
    c.queue_max_age_ms = 100;
    c.video_queue_kb = 4096;
    CHECK(media_init(&m, &c, err, sizeof err) == 0 && media_settle(&m, 2000) == 0, "media for the stale test (%s)", err);
    fs_reset(&f);
    m.video.sink = &f.base;
    memset(&ss, 0, sizeof ss);
    memset(&st, 0, sizeof st);
    st.type = AP_ST_MAIN_SCREEN;
    memcpy(st.read_key, KEY, 32);
    media_test_item_hook = hk_item;
    m.cb.stream_connected(m.cb.ctx, &ss, &st);
    screen_dir_init(&d, KEY);
    b = records(&g_s, &d, 0, 45, 1, &n);
    hk_set("video", MW_DATA, 400); /* the first chunk waits: everything behind it gets old */
    for (off = 0; off < n;) {
        size_t k = n - off < 4096 ? n - off : 4096;
        m.cb.stream_data(m.cb.ctx, &ss, &st, b + off, k);
        off += k;
    }
    free(b);
    CHECK(media_settle(&m, 5000) == 0, "drained");
    mw_lock(&m.vw);
    stale = m.vpub.st.drop_stale;
    dec0 = m.vpub.st.decoded;
    mw_unlock(&m.vw);
    pthread_mutex_lock(&m.mx);
    kf = m.kf_main;
    pthread_mutex_unlock(&m.mx);
    CHECK(stale > 0 && kf, "old data: %llu pictures dropped as stale, a keyframe requested", stale);
    b = records(&g_s, &d, 60, 90, 0, &n); /* the next IDR (GOP 30) on the same connection */
    m.cb.stream_data(m.cb.ctx, &ss, &st, b, n);
    free(b);
    CHECK(media_settle(&m, 5000) == 0, "drained again");
    mw_lock(&m.vw);
    dec1 = m.vpub.st.decoded;
    mw_unlock(&m.vw);
    CHECK(dec1 >= dec0 + 30, "fresh data from the IDR on: decoded again (%llu -> %llu)", dec0, dec1);
    m.cb.stream_teardown(m.cb.ctx, &ss, &st);
    media_test_item_hook = NULL;
    media_free(&m);
    {
        char lp[600], *t;
        snprintf(lp, sizeof lp, "%s/media.log", g_dir);
        t = log_text(lp);
        CHECK(t && strstr(t, "video: queued screen data older than 100 ms") && strstr(t, " stale; "), "stale in the log and in the stream end line");
        free(t);
    }
}

/* the latency fields of the statistics line: touch_ms, age110_ms, age111_ms, rtt_ms (statistics only) */
static void ms_sleep(unsigned ms)
{
    struct timespec ts = {ms / 1000u, (long)(ms % 1000u) * 1000000L};
    nanosleep(&ts, NULL);
}
static void lat_feed(ap_media *m, ap_session *ss, ap_stream *st, const h264_stream *hs, screen_dir *d, size_t i)
{
    size_t n;
    uint8_t *b = records(hs, d, i, i + 1, i == 0, &n); /* one frame record per call: one queue item, one age sample */
    m->cb.stream_data(m->cb.ctx, ss, st, b, n);
    free(b);
}
/* data queued while the cluster thread was in its tick: it handles the item with a clock read before the item was stamped, and
 * must not take it for old data (a difference that wraps would drop the frame and request a keyframe) */
static void stale_newer_stamp_tests(void)
{
    static ap_conf c;
    static ap_media m;
    static ap_session ss;
    ap_stream alt;
    screen_dir d;
    char err[200];
    unsigned long long stale;
    size_t i;
    int k, hits = 0;
    media_conf(&c, "newer");
    c.queue_max_age_ms = 5000; /* nothing here really waits that long */
    c.cluster_enable = 1;
    c.alt.enable = 1;
    c.cluster_create_ring = 1;
    snprintf(c.cluster_src_dir, sizeof c.cluster_src_dir, "%s/newer-src", g_dir);
    snprintf(c.cluster_ring_path, sizeof c.cluster_ring_path, "%s/newer-ring.bin", g_dir);
    snprintf(c.cluster_idr_path, sizeof c.cluster_idr_path, "%s/newer-idr", g_dir);
    mkdir(c.cluster_src_dir, 0700);
    CHECK(media_init(&m, &c, err, sizeof err) == 0 && m.cw.started && media_settle(&m, 2000) == 0, "media for the newer-stamp test (%s)", err);
    memset(&ss, 0, sizeof ss);
    memset(&alt, 0, sizeof alt);
    alt.type = AP_ST_ALT_SCREEN;
    memcpy(alt.read_key, KEY, 32);
    m.cb.stream_connected(m.cb.ctx, &ss, &alt);
    screen_dir_init(&d, KEY);
    lat_feed(&m, &ss, &alt, &g_h, &d, 0);
    CHECK(media_settle(&m, 2000) == 0, "newer stamp: 111 connected");
    c.test_hooks = 1;
    strcpy(c.test_stall_thread, "cluster");
    __atomic_store_n(&m.stall_done[1], 1, __ATOMIC_SEQ_CST);
    c.test_stall_ms = 60;
    for (i = 1; i <= 5; i++) {
        __atomic_store_n(&m.stall_done[1], 0, __ATOMIC_SEQ_CST); /* the next tick takes 60 ms */
        for (k = 0; k < 1000 && !__atomic_load_n(&m.stall_done[1], __ATOMIC_SEQ_CST); k++)
            ms_sleep(1);
        hits += __atomic_load_n(&m.stall_done[1], __ATOMIC_SEQ_CST);
        lat_feed(&m, &ss, &alt, &g_h, &d, i);
        CHECK(media_settle(&m, 2000) == 0, "newer stamp: frame %u taken", (unsigned)i);
    }
    mw_lock(&m.cw);
    stale = m.cpub.stale;
    mw_unlock(&m.cw);
    CHECK(hits == 5 && stale == 0, "data stamped after the thread's clock is not stale (%d slow ticks, %llu stale)", hits, stale);
    m.cb.stream_teardown(m.cb.ctx, &ss, &alt);
    media_free(&m);
}
static int lat_field(const char *t, const char *name, unsigned v[5])
{
    const char *p = t ? strstr(t, name) : NULL;
    char fmt[64];
    snprintf(fmt, sizeof fmt, "%s n %%u p50 %%u p95 %%u max %%u out %%u", name);
    return p && sscanf(p, fmt, &v[0], &v[1], &v[2], &v[3], &v[4]) == 5;
}
static void latency_tests(void)
{
    static ap_conf c;
    static ap_media m;
    static fsink f;
    static ap_session ss;
    ap_stream st, alt;
    screen_dir d, da;
    char err[200], *t;
    unsigned tv[5] = {0}, a0[5] = {0}, a1[5] = {0}, rn = 0, rp = 0, rm = 0;
    uint64_t now;
    media_conf(&c, "latency");
    snprintf(c.stats_log_path, sizeof c.stats_log_path, "%s/latency-stats.log", g_dir);
    c.stats_log_interval_s = 3600;
    c.cluster_enable = 1;
    c.alt.enable = 1;
    c.cluster_create_ring = 1;
    snprintf(c.cluster_src_dir, sizeof c.cluster_src_dir, "%s/lat-src", g_dir);
    snprintf(c.cluster_ring_path, sizeof c.cluster_ring_path, "%s/lat-ring.bin", g_dir);
    snprintf(c.cluster_idr_path, sizeof c.cluster_idr_path, "%s/lat-idr", g_dir);
    mkdir(c.cluster_src_dir, 0700);
    CHECK(media_init(&m, &c, err, sizeof err) == 0 && m.cw.started && media_settle(&m, 2000) == 0, "media for the latency test (%s)", err);
    fs_reset(&f);
    m.video.sink = &f.base;
    memset(&ss, 0, sizeof ss);
    memset(&st, 0, sizeof st);
    memset(&alt, 0, sizeof alt);
    st.type = AP_ST_MAIN_SCREEN;
    alt.type = AP_ST_ALT_SCREEN;
    memcpy(st.read_key, KEY, 32);
    memcpy(alt.read_key, KEY, 32);
    m.cb.stream_connected(m.cb.ctx, &ss, &st);
    m.cb.stream_connected(m.cb.ctx, &ss, &alt);
    screen_dir_init(&d, KEY);
    screen_dir_init(&da, KEY);
    CHECK(media_settle(&m, 2000) == 0, "latency: 110 and 111 connected");
    /* the statistics period as stats_begin starts it (the session callback would also write HMI files) */
    m.st.on = 1;
    m.st.start_ns = m.st.last_ns = ap_now_ns();
    m.st.next_ns = m.st.last_ns + 3600000000000ull;
    strcpy(m.st.id, "lat");
    /* not synced: no ages */
    media_tick(&m, ap_now_ns());
    lat_feed(&m, &ss, &st, &g_s, &d, 0);
    lat_feed(&m, &ss, &st, &g_s, &d, 1);
    CHECK(media_settle(&m, 2000) == 0, "latency: frames before the clock sync");
    /* the phone clock: at our time now it reads frame 3's time + 100 ms (frame i: i/30 s) */
    now = ap_now_ns();
    ss.tc.synced = ss.tc.client_time_received = 1;
    ss.tc.sync_offset_ns = (int64_t)(timing_q32_to_ns(3 * PHONE_NTP_STEP) + 100000000ull) - (int64_t)now;
    ss.tc.rtt_us[0] = 5000;
    ss.tc.rtt_us[1] = 7400;
    media_tick(&m, ap_now_ns());   /* clock taken, the responses so far seen */
    ss.tc.rtt_count = 2;           /* two new responses: 5 ms and 7 ms */
    media_tick(&m, ap_now_ns());
    lat_feed(&m, &ss, &st, &g_s, &d, 2);
    lat_feed(&m, &ss, &st, &g_s, &d, 3);
    lat_feed(&m, &ss, &alt, &g_h, &da, 0); /* config + frame 0: ntp 0, never an age sample */
    lat_feed(&m, &ss, &alt, &g_h, &da, 1);
    lat_feed(&m, &ss, &alt, &g_h, &da, 2);
    CHECK(media_settle(&m, 2000) == 0, "latency: frames after the sync");
    /* touch-down on a busy screen: not timed; after 300 ms of silence: timed to the next frame */
    media_note_touch_down(&m, ap_now_ns());
    mw_lock(&m.vw);
    CHECK(m.vpub.touch_t0_ns == 0, "touch-down within 250 ms of screen data: not timed");
    mw_unlock(&m.vw);
    media_note_touch_down(&m, m.v_last_data_ns - 1000000u); /* the round's clock, read before the data of the same round */
    mw_lock(&m.vw);
    CHECK(m.vpub.touch_t0_ns == 0, "touch-down with a clock older than the screen data: not timed (no wrap)");
    m.vpub.touch_t0_ns = 0;
    mw_unlock(&m.vw);
    ms_sleep(300);
    media_note_touch_down(&m, ap_now_ns());
    ms_sleep(40);
    lat_feed(&m, &ss, &st, &g_s, &d, 4);
    CHECK(media_settle(&m, 2000) == 0, "latency: the frame after the touch");
    media_note_touch_down(&m, ap_now_ns()); /* right after data again: not timed */
    lat_feed(&m, &ss, &st, &g_s, &d, 5);
    CHECK(media_settle(&m, 2000) == 0, "latency: one more frame");
    m.st.next_ns = 0;
    media_tick(&m, ap_now_ns()); /* the statistics line */
    t = log_text(c.stats_log_path);
    CHECK(t && !strstr(t, "clk_ppm"), "clk_ppm: none on the first line (no offset at the other end)");
    CHECK(lat_field(t, "touch_ms", tv) && tv[0] == 1 && tv[3] >= 40 && tv[3] < 200 && tv[4] == 0,
          "touch_ms: one idle touch-down, 40 ms to the next frame (n %u max %u out %u)", tv[0], tv[3], tv[4]);
    /* frames 2, 3 at about phone time frame 3 + 100 ms: 133 and 100 ms old; 4, 5 about 340 ms later: about 410 and 380 */
    CHECK(lat_field(t, "age110_ms", a0) && a0[0] == 4 && a0[4] == 0 && a0[1] >= 100 && a0[1] < 160 && a0[3] >= 400 && a0[3] < 500,
          "age110_ms: only frames after the sync, phone frame time to arrival (n %u p50 %u max %u out %u)", a0[0], a0[1], a0[3], a0[4]);
    CHECK(lat_field(t, "age111_ms", a1) && a1[0] == 2 && a1[4] == 0 && a1[3] >= 166 && a1[3] < 230,
          "age111_ms: alt screen frames 1 and 2: 166 and 133 ms (n %u p50 %u max %u)", a1[0], a1[1], a1[3]);
    CHECK(t && strstr(t, "rtt_ms n ") && sscanf(strstr(t, "rtt_ms n "), "rtt_ms n %u p50 %u max %u", &rn, &rp, &rm) == 3 && rn == 2 &&
              rp == 5 && rm == 7,
          "rtt_ms: the raw delay of each new timing response (n %u p50 %u max %u)", rn, rp, rm);
    free(t);
    /* nonsense: a clock 1 h off counts as out, not as an age */
    ss.tc.sync_offset_ns += 3600000000000ll;
    m.st.next_ns = m.st.last_ns + 3600000000000ull;
    media_tick(&m, ap_now_ns());
    lat_feed(&m, &ss, &st, &g_s, &d, 6);
    CHECK(media_settle(&m, 2000) == 0, "latency: a frame with a wrong clock");
    m.st.next_ns = 0;
    media_tick(&m, ap_now_ns());
    t = log_text(c.stats_log_path);
    CHECK(t && strstr(t, "age110_ms n 0 p50 0 p95 0 max 0 out 1"), "a clock far off: the age counted as out only");
    CHECK(t && strstr(t, "q_wait_max_ms ") && strstr(t, " clk_ppm "), "clk_ppm: on the second line (offset valid at both ends)");
    free(t);
    m.cb.stream_teardown(m.cb.ctx, &ss, &st);
    m.cb.stream_teardown(m.cb.ctx, &ss, &alt);
    media_free(&m);
}

/* visit 6 live drive (2026-12-04): the audio part of the statistics line. The first six fields keep their order (a parser reads them),
   the new ones follow "lost N"; counters are deltas per period, tsjump_max_ms is the largest so far */
static void audio_stat_text_tests(void)
{
    media_audio a;
    media_audio_pub p;
    char t[400];
    memset(&a, 0, sizeof a);
    memset(&p, 0, sizeof p);
    a.type = 102;
    p.packets = 468; p.depth = 29; p.depth_max = 47; p.latency_ms = 1000; p.lost = 0; p.underruns = 0;
    p.resyncs = 1; p.duplicates = 2; p.late = 3; p.tsjump = 4; p.tsjump_max_us = 2345678;
    media_audio_stat_text(t, sizeof t, &a, &p, 940);
    CHECK(!strcmp(t, "audio 102 pk 468 depth 29/47 lat 1000 under 0 lost 0 resync 1 dup 2 late 3 tsjump 4 tsjump_max_ms 2345 ctl 940 |"),
          "audio stats text: %s", t);
    /* the next period: only what happened since (pk / under / lost are moved by the caller, the new ones here) */
    a.prev_packets = 468;
    p.packets = 936; p.tsjump = 5; p.late = 3; p.resyncs = 1;
    media_audio_stat_text(t, sizeof t, &a, &p, 1000);
    CHECK(strstr(t, "pk 468 ") && strstr(t, "resync 0 dup 0 late 0 tsjump 1 tsjump_max_ms 2345 ctl 60 |"), "audio stats text deltas: %s", t);
    /* stream 102 with the servo: its fields follow ctl, splices as a delta */
    p.servo_on = 1; p.servo_ppm = -1250; p.splices = 2;
    media_audio_stat_text(t, sizeof t, &a, &p, 1000);
    CHECK(strstr(t, "ctl 0 servo_ppm -1250 splice 2 |"), "audio stats text, servo fields: %s", t);
    a.type = 101;
    media_audio_stat_text(t, sizeof t, &a, &p, 1000);
    CHECK(!strstr(t, "servo_ppm"), "no servo fields on another stream");
    {
        unsigned ty = 0;
        CHECK(sscanf(t, "audio %u pk %*u depth %*u/%*u lat %*u under %*u lost %*u", &ty) == 1 && ty == 101,
              "the existing field order still parses");
    }
}

/* visit 6: data that waited only for the decoder open (NVSS ~480 ms) is not stale */
static void open_wait_tests(void)
{
    static ap_conf c;
    static ap_media m;
    static fsink f;
    static ap_session ss;
    ap_stream st;
    screen_dir d;
    char err[200];
    uint8_t *b;
    size_t n, off;
    unsigned long long stale, dec;
    media_conf(&c, "openwait");
    c.queue_max_age_ms = 100;
    c.video_queue_kb = 4096;
    CHECK(media_init(&m, &c, err, sizeof err) == 0 && media_settle(&m, 2000) == 0, "media for the open-wait test (%s)", err);
    fs_reset(&f);
    f.open_delay_ms = 400;
    m.video.sink = &f.base;
    memset(&ss, 0, sizeof ss);
    memset(&st, 0, sizeof st);
    st.type = AP_ST_MAIN_SCREEN;
    memcpy(st.read_key, KEY, 32);
    m.cb.stream_connected(m.cb.ctx, &ss, &st);
    screen_dir_init(&d, KEY);
    b = records(&g_s, &d, 0, 30, 1, &n);
    for (off = 0; off < n;) {
        size_t k = n - off < 4096 ? n - off : 4096;
        m.cb.stream_data(m.cb.ctx, &ss, &st, b + off, k);
        off += k;
    }
    free(b);
    CHECK(media_settle(&m, 5000) == 0, "open wait: drained");
    mw_lock(&m.vw);
    stale = m.vpub.st.drop_stale;
    dec = m.vpub.st.decoded;
    mw_unlock(&m.vw);
    CHECK(f.opens == 1 && stale == 0 && dec >= 30,
          "data queued behind a 400 ms decoder open (queue_max_age_ms 100): not stale, all decoded (%llu stale, %llu decoded, "
          "%u opens)", stale, dec, f.opens);
    CHECK(m.vt_open_to_ns > m.vt_open_from_ns && m.vt_open_to_ns - m.vt_open_from_ns >= 400000000ull,
          "the open window measured on the video thread (%llu ms)", (unsigned long long)((m.vt_open_to_ns - m.vt_open_from_ns) / 1000000u));
    m.cb.stream_teardown(m.cb.ctx, &ss, &st);
    media_free(&m);
    {
        char lp[600], *t;
        snprintf(lp, sizeof lp, "%s/media.log", g_dir);
        t = log_text(lp);
        CHECK(t && strstr(t, "video: decoder open took ") && strstr(t, "data queued meanwhile is not counted as old"),
              "the long open is logged");
        free(t);
    }
}

/* F, G: the video thread's tick while the backend has queued work; the yield's bounded wait for the threads */
static unsigned g_tk_n;
static pthread_mutex_t g_tk_mx = PTHREAD_MUTEX_INITIALIZER;
static int tk_tick(video_sink *s)
{
    (void)s;
    pthread_mutex_lock(&g_tk_mx);
    g_tk_n++;
    pthread_mutex_unlock(&g_tk_mx);
    return 1; /* work queued (a dmdt call waiting) */
}
static void tick_release_tests(void)
{
    static ap_conf c;
    static ap_media m;
    static fsink f;
    static ap_session ss;
    static struct video_sink_ops ops;
    ap_stream st;
    char err[200];
    unsigned n0, n1;
    uint64_t t0;
    media_conf(&c, "tick");
    fs_reset(&f);
    ops = FS_OPS;
    ops.tick = tk_tick;
    f.base.ops = &ops;
    media_test_vsink = &f.base; /* the backend says "work queued" in every tick */
    CHECK(media_init(&m, &c, err, sizeof err) == 0 && media_settle(&m, 2000) == 0, "media for the tick test (%s)", err);
    media_test_vsink = NULL;
    nva_sleep_ms(50);
    pthread_mutex_lock(&g_tk_mx);
    n0 = g_tk_n;
    pthread_mutex_unlock(&g_tk_mx);
    nva_sleep_ms(300);
    pthread_mutex_lock(&g_tk_mx);
    n1 = g_tk_n;
    pthread_mutex_unlock(&g_tk_mx);
    CHECK(n0 >= 1 && n1 - n0 >= 8, "queued backend work: the video thread ticks every 20 ms (%u ticks in 300 ms)", n1 - n0);
    /* G: the yield waits for the decoder's release, bounded */
    memset(&ss, 0, sizeof ss);
    memset(&st, 0, sizeof st);
    st.type = AP_ST_MAIN_SCREEN;
    memcpy(st.read_key, KEY, 32);
    media_test_item_hook = hk_item;
    m.cb.stream_connected(m.cb.ctx, &ss, &st);
    CHECK(media_settle(&m, 2000) == 0, "110 on the thread");
    hk_set("video", MEDIA_VCMD_END, 150);
    m.cb.stream_teardown(m.cb.ctx, &ss, &st);
    t0 = ap_now_ns();
    CHECK(media_wait_released(&m, MEDIA_RELEASE_MS) == 0 && ms_since(t0) >= 100 && ms_since(t0) < 450 && f.releases == 1,
          "yield: waited %llu ms for the release, then went on", (unsigned long long)ms_since(t0));
    m.cb.stream_connected(m.cb.ctx, &ss, &st);
    CHECK(media_settle(&m, 2000) == 0, "110 again");
    hk_set("video", MEDIA_VCMD_END, 1200);
    m.cb.stream_teardown(m.cb.ctx, &ss, &st);
    t0 = ap_now_ns();
    CHECK(media_wait_released(&m, MEDIA_RELEASE_MS) == -1 && ms_since(t0) >= 490 && ms_since(t0) < 700,
          "a release slower than 500 ms: the yield goes on after %llu ms", (unsigned long long)ms_since(t0));
    hk_wait_out(2000);
    media_test_item_hook = NULL;
    media_free(&m);
}

/* D: exit within the supervisor's window: all threads stop in parallel under one deadline, a slow nvaudio close and a video thread
   that does not end at all; the writer / reader at prio_audio when their own keys are 0 */
static void exit_tests(void)
{
    static ap_conf c;
    static ap_media m;
    static fsink f;
    static ap_session ss;
    ap_stream st, sa;
    char err[200], lp[600], *t;
    uint16_t p1 = 0, p2 = 0;
    uint64_t t0;
    snprintf(lp, sizeof lp, "%s/media.log", g_dir);
    media_conf(&c, "exit");
    strcpy(c.audio_sink, "nvaudio");
    strcpy(c.mic_source, "nvaudio");
    snprintf(c.nvaudio_lib, sizeof c.nvaudio_lib, "%s/libnvaudio.so", g_stub);
    c.prio_audio = 22;
    c.prio_audio_writer = 0;
    c.prio_audio_reader = 0;
    /* every library close blocks 3 s (the sink / source give up after 500 ms); set before any thread of this test runs and left
       set (detached threads may still read it) */
    setenv("FAKE_NVA_CLOSE_MS", "3000", 1);
    media_test_item_hook = hk_item;
    CHECK(media_init(&m, &c, err, sizeof err) == 0 && media_settle(&m, 2000) == 0, "media with nvaudio (%s)", err);
    fs_reset(&f);
    m.video.sink = &f.base;
    memset(&ss, 0, sizeof ss);
    ss.peer_ip = 0x7f000001u;
    memset(&sa, 0, sizeof sa);
    sa.type = AP_ST_MAIN_AUDIO;
    strcpy(sa.audio_type, "default");
    sa.audio_format = 0x10000000; /* Opus 16 kHz: the microphone runs */
    sa.spf = 320;
    sa.phone_data_port = 9;
    memcpy(sa.read_key, KEY, 32);
    memcpy(sa.write_key, KEY, 32);
    sa.dfd = net_udp_bind("127.0.0.1", 0, &p1);
    m.cb.stream_setup(m.cb.ctx, &ss, &sa);
    CHECK(m.au[0].used && m.au[0].mic, "100 with the microphone from nvaudio");
    memset(&st, 0, sizeof st);
    st.type = AP_ST_MAIN_SCREEN;
    memcpy(st.read_key, KEY, 32);
    m.cb.stream_connected(m.cb.ctx, &ss, &st);
    CHECK(media_settle(&m, 2000) == 0, "110 on the video thread");
    hk_set("video", MEDIA_VCMD_END, 4000); /* the video thread will not end in time */
    t0 = ap_now_ns();
    media_shutdown(&m, "sigterm");
    media_free(&m);
    CHECK(ms_since(t0) < 3000 && m.orph_v && !m.orph_a && !m.orph_c, "exit in %llu ms (< 3 s): the video thread left running, the audio "
          "thread joined", (unsigned long long)ms_since(t0));
    close(sa.dfd);
    (void)p2;
    t = log_text(lp);
    CHECK(t && strstr(t, "media: video thread did not end within 2500 ms at exit") && strstr(t, "reader did not end within 500 ms") &&
              strstr(t, "writer priority 22") && strstr(t, "reader priority 22"),
          "the orphan and the slow close in the log; nvaudio writer and microphone reader at prio_audio (22) with their keys 0");
    free(t);
    hk_wait_out(5000); /* the left thread finishes on its own (its objects were kept) */
    nva_sleep_ms(100);
    tlog_drain(); /* its last lines */
    media_test_item_hook = NULL;
}

/* J: a main loop line after queued thread lines comes after them in the log */
static void *tlog_one(void *arg)
{
    (void)arg;
    tlog(WL_INFO, "%s", "tlog order: the thread's line");
    return NULL;
}
static void tlog_order_tests(void)
{
    pthread_t th;
    char lp[600], *t;
    tlog_init();
    wlcp_log_set_before(tlog_before_log);
    CHECK(pthread_create(&th, NULL, tlog_one, NULL) == 0 && pthread_join(th, NULL) == 0 && tlog_pending() == 1, "one line queued");
    wlcp_log(WL_INFO, "%s", "tlog order: the main loop's line");
    wlcp_log_set_before(NULL);
    snprintf(lp, sizeof lp, "%s/media.log", g_dir);
    t = log_text(lp);
    CHECK(tlog_pending() == 0 && t && strstr(t, "tlog order: the thread's line") &&
              strstr(t, "tlog order: the thread's line") < strstr(t, "tlog order: the main loop's line"),
          "wlcp_log writes the queued thread line first");
    free(t);
}

static void tune_tests(void)
{
    static ap_conf c, ref;
    char p[600], ig[160], err[200], ap[400];
    FILE *fp;
    int i;
    snprintf(p, sizeof p, "%s/tune.conf", g_dir);
    ap_conf_defaults(&c);
    ref = c;
    remove(p);
    CHECK(ap_conf_load_tune(&c, p, ig, sizeof ig, ap, sizeof ap, err, sizeof err) == 1 && !memcmp(&c, &ref, sizeof c), "no file: nothing (1)");
    fp = fopen(p, "w");
    fprintf(fp, "# tuning\n\nprio_audio = 20\naudio_jitter_ms = 80\nlisten_port = 1\nfoo = 2\nkeyframe_min_ms = \"500\"\n"
                "alt_keyframe_frames=30\nprio_main=11\nprio_video_thread=16\nprio_cluster=14\nprio_audio_writer=18\n"
                "prio_audio_reader=18\naudio_latency_ms=60\nqueue_max_age_ms=400\nmain_keyframe_frames=15\nmain_fps=25\nalt_fps=30\ncluster_owner_idle_ms=2500\nalt_audio_min_ms=200\nmusic_servo_max_ppm=2500\n");
    fclose(fp);
    CHECK(ap_conf_load_tune(&c, p, ig, sizeof ig, ap, sizeof ap, err, sizeof err) == 0 && c.prio_audio == 20 && c.audio_jitter_ms == 80 &&
              c.keyframe_min_ms == 500 && c.alt_keyframe_frames == 30 && c.prio_main == 11 && c.prio_video_thread == 16 &&
              c.prio_cluster == 14 && c.prio_audio_writer == 18 && c.prio_audio_reader == 18 && c.audio_latency_ms == 60 &&
              c.queue_max_age_ms == 400 && c.main_keyframe_frames == 15 && c.main.fps == 25 && c.alt.fps == 30 && c.cluster_owner_idle_ms == 2500 && c.alt_audio_min_ms == 200 && c.music_servo_max_ppm == 2500 &&
              c.listen_port == ref.listen_port,
          "every whitelisted key applied, listen_port not");
    CHECK(!strcmp(ig, "listen_port,foo"), "the others named (never their values): %s", ig);
    CHECK(!strcmp(ap, "prio_audio=20 audio_jitter_ms=80 keyframe_min_ms=500 alt_keyframe_frames=30 prio_main=11 prio_video_thread=16 "
                      "prio_cluster=14 prio_audio_writer=18 prio_audio_reader=18 audio_latency_ms=60 queue_max_age_ms=400 "
                      "main_keyframe_frames=15 main_fps=25 alt_fps=30 cluster_owner_idle_ms=2500 alt_audio_min_ms=200 music_servo_max_ppm=2500"),
          "each applied key=value for the log: %s", ap);
    for (i = 0; ap_conf_tune_keys()[i]; i++)
        ;
    CHECK(i == 21, "21 tunable keys (with duck_soft_level, duck_soft_max_ms, duck_mode)");
    {
        static const char *const BAD[] = {"prio_audio = 20\nprio_main = 99\n", "prio_audio = 20\nthis line has no equals\n",
                                          "audio_jitter_ms = 9000\n", "keyframe_min_ms = 1x\n", "prio_audio = 31\n",
                                          "audio_jitter_ms = 80\nprio_audio_writer = 40\n"};
        size_t k;
        for (k = 0; k < sizeof BAD / sizeof BAD[0]; k++) {
            ap_conf_defaults(&c);
            fp = fopen(p, "w");
            fputs(BAD[k], fp);
            fclose(fp);
            CHECK(ap_conf_load_tune(&c, p, ig, sizeof ig, ap, sizeof ap, err, sizeof err) == -1 && !memcmp(&c, &ref, sizeof c),
                  "damaged file %u: nothing of it applied (%s)", (unsigned)k, err);
        }
        ap_conf_defaults(&c);
        fp = fopen(p, "w");
        for (k = 0; k < 200; k++)
            fputs("# a long comment line, many of them, the file is not small any more\n", fp);
        fclose(fp);
        CHECK(ap_conf_load_tune(&c, p, ig, sizeof ig, ap, sizeof ap, err, sizeof err) == -1 && strstr(err, "4 KB"), "more than 4 KB: ignored");
        ap_conf_defaults(&c);
        fp = fopen(p, "w");
        fputs("prio_audio = 30\n", fp);
        fclose(fp);
        CHECK(ap_conf_load_tune(&c, p, ig, sizeof ig, ap, sizeof ap, err, sizeof err) == 0 && c.prio_audio == 30, "priority 30 taken (the cap)");
    }
    remove(p);
    {   /* not a regular file: refused at once, never a blocking open (a FIFO without a writer, a directory) */
        uint64_t t0 = ap_now_ns();
        ap_conf_defaults(&c);
        CHECK(mkfifo(p, 0600) == 0 && ap_conf_load_tune(&c, p, ig, sizeof ig, ap, sizeof ap, err, sizeof err) == -1 &&
                  strstr(err, "not a regular file") && ap_now_ns() - t0 < 1000000000ull && !memcmp(&c, &ref, sizeof c),
              "a FIFO: refused without blocking (%s)", err);
        remove(p);
        CHECK(mkdir(p, 0700) == 0 && ap_conf_load_tune(&c, p, ig, sizeof ig, ap, sizeof ap, err, sizeof err) == -1 &&
                  strstr(err, "not a regular file"), "a directory: refused");
        rmdir(p);
    }
}

static void statlog_tests(void)
{
    statlog s;
    char p[600], p1[620], line[100];
    struct stat sb;
    int i;
    snprintf(p, sizeof p, "%s/statdir/stats.log", g_dir);
    snprintf(p1, sizeof p1, "%s.1", p);
    statlog_init(&s, p, 1024, 0);
    for (i = 0; i < 100; i++) {
        snprintf(line, sizeof line, "line %03d with some numbers 1 2 3 4 5 6 7 8 9 10", i);
        statlog_write(&s, (uint64_t)i, line);
    }
    CHECK(s.lines == 100 && s.rotations >= 4 && s.failures == 0, "100 lines, rotated %lu times, directory made", s.rotations);
    CHECK(stat(p, &sb) == 0 && sb.st_size <= 1024 && stat(p1, &sb) == 0 && sb.st_size <= 1024 && sb.st_size > 900,
          "both files within the cap");
    {
        char *t = log_text(p);
        CHECK(t && strstr(t, "99 line 099 with") && !strstr(t, "line 000"), "the newest line in the file, the oldest gone");
        free(t);
    }
    /* free-space floor of the log directory: 1024 KB is there on the host; an impossible floor refuses every line (counted, the
       file untouched) and is looked at again every STATLOG_FLOOR_EVERY lines, not at every line */
    {
        struct stat before;
        CHECK(stat(p, &before) == 0, "stats log there before the floor checks");
        statlog_init(&s, p, 1024, 1024);
        CHECK(statlog_write(&s, 200, "floor ok line") == 0 && s.lines == 1, "1024 KB floor: written");
        statlog_init(&s, p, 1024, 0x7fffffffu);
        CHECK(stat(p, &before) == 0, "stats log there");
        for (i = 0; i < 40; i++)
            statlog_write(&s, (uint64_t)(300 + i), "below the floor");
        CHECK(s.lines == 0 && s.failures == 40 && stat(p, &sb) == 0 && sb.st_size == before.st_size,
              "below the floor: nothing written, %lu refused", s.failures);
        s.floor_kb = 1024; /* space came back: taken up at the next check (line 65 of this run) */
        for (i = 0; i < 25; i++)
            statlog_write(&s, (uint64_t)(400 + i), "space back");
        CHECK(s.lines == 1 && s.failures == 64, "space back: written again from the next check on (%lu lines)", s.lines);
    }
    statlog_init(&s, "", 1024, 0);
    CHECK(statlog_write(&s, 1, "x") == -1 && s.failures == 0, "empty path: off");
}

static void *tlog_burst(void *arg)
{
    int i;
    (void)arg;
    for (i = 0; i < 100; i++)
        tlog(WL_INFO, "tlog test line %d from a thread", i);
    return NULL;
}

static void tlog_tests(void)
{
    pthread_t th;
    char lp[600], *t;
    unsigned long lost0 = tlog_lost_total();
    tlog_init();
    CHECK(pthread_create(&th, NULL, tlog_burst, NULL) == 0 && pthread_join(th, NULL) == 0, "100 lines from another thread");
    CHECK(tlog_pending() == TLOG_QUEUE && tlog_lost_total() - lost0 == 100 - TLOG_QUEUE, "queue full at %d, the rest counted",
          TLOG_QUEUE);
    tlog(WL_INFO, "%s", "tlog test line from the main thread");
    CHECK(tlog_pending() == 0, "a main thread line writes the queue first");
    snprintf(lp, sizeof lp, "%s/media.log", g_dir);
    t = log_text(lp);
    CHECK(t && strstr(t, "tlog test line 0 from a thread") && strstr(t, "tlog test line 63 from a thread") &&
              !strstr(t, "tlog test line 64 from a thread") && strstr(t, "36 line(s) of the media threads lost") &&
              strstr(t, "tlog test line 63 from a thread") < strstr(t, "tlog test line from the main thread"),
          "queued lines in order before the main thread's, the loss in one line");
    free(t);
}

/* ---------------- the supervisor's hint file -> session file (hotspot=want) ---------------- */
static int file_is(const char *path, const char *text)
{
    size_t n;
    uint8_t *b = slurp(path, &n);
    int r = b && n == strlen(text) && !memcmp(b, text, n);
    free(b);
    return r;
}

/* the file cannot be written or removed (a full or read-only ramdisk): tried again every refresh_ms, never a busy loop */
static void hmi_retry_tests(void)
{
    hmi_ipc h;
    char sp[400], tmp[420], hp[400], in[420], lp[600], *a, *b;
    struct stat sb;
    int i;
    snprintf(sp, sizeof sp, "%s/retry/hmi/session", g_dir);
    snprintf(tmp, sizeof tmp, "%s.new", sp);
    snprintf(hp, sizeof hp, "%s/retry/hint", g_dir);
    snprintf(lp, sizeof lp, "%s/media.log", g_dir);
    /* a session shown, no write works (a directory is where the temporary file goes) */
    hmi_init(&h, sp, "", 1000);
    CHECK(mkdir(tmp, 0755) == 0, "retry: writes blocked");
    hmi_new_id(&h, 1);
    CHECK(hmi_publish(&h, HMI_OFFERED, "P", "aa:bb:cc:dd:ee:ff", NULL, 100) == -1 && hmi_timeout_ms(&h, 100) == 1000,
          "failed first write: the next try after refresh_ms, not at once (%d)", hmi_timeout_ms(&h, 100));
    a = log_text(lp);
    for (i = 0; i < 1000; i++)
        hmi_tick(&h, 101 + (uint64_t)i);
    CHECK(h.write_errors == 2 && hmi_timeout_ms(&h, 1100) == 1000, "1000 rounds in one second: one more try (%u)", h.write_errors);
    b = log_text(lp);
    CHECK(a && b && !strcmp(a, b), "retry: failures at the refresh are not logged one by one");
    free(a);
    free(b);
    rmdir(tmp);
    hmi_tick(&h, 2100);
    CHECK(file_has(sp, "state=offered\n"), "writable again: the file is there at the next try");
    /* the directory goes away (ramdisk cleaned): made again by the same write */
    {
        char hd[420];
        unsigned we = h.write_errors;
        snprintf(hd, sizeof hd, "%s/retry/hmi", g_dir);
        remove(sp);
        CHECK(rmdir(hd) == 0, "retry: directory gone");
        hmi_tick(&h, 3100);
        CHECK(file_has(sp, "state=offered\n") && h.write_errors == we, "directory gone: made again, the file written, no error counted");
    }
    /* the session ends and its file cannot be removed (a directory with an entry stands in for it) */
    remove(sp);
    snprintf(in, sizeof in, "%s/x", sp);
    mkdir(sp, 0755);
    put(in, "x");
    hmi_clear(&h);
    CHECK(h.state == HMI_NONE && hmi_timeout_ms(&h, 2200) == 0, "file not removed at the session end: looked at again");
    hmi_tick(&h, 2200);
    CHECK(stat(sp, &sb) == 0 && hmi_timeout_ms(&h, 2200) == 1000, "still not removed: next try after refresh_ms");
    remove(in);
    rmdir(sp);
    put(sp, "v=1\n");
    hmi_tick(&h, 3200);
    CHECK(stat(sp, &sb) != 0 && hmi_timeout_ms(&h, 3200) == -1, "removed at the next try, then nothing to do");
    /* without a session: the hint file's write */
    hmi_set_hint_path(&h, hp);
    put(hp, "hotspot=want\n");
    mkdir(tmp, 0755);
    hmi_tick(&h, 4000);
    CHECK(stat(sp, &sb) != 0 && hmi_timeout_ms(&h, 4000) == 1000, "hint write failed: next try after refresh_ms");
    rmdir(tmp);
    hmi_tick(&h, 5000);
    CHECK(file_is(sp, "v=1\nhotspot=want\n"), "hint write done at the next try");
    hmi_close(&h);
    remove(hp);
    /* no session path: the part is off, also with a session */
    hmi_init(&h, "", "", 1000);
    hmi_new_id(&h, 2);
    CHECK(hmi_publish(&h, HMI_UP, "P", "", NULL, 100) == 0 && hmi_timeout_ms(&h, 100) == -1, "no session path: no timer (%d)",
          hmi_timeout_ms(&h, 100));
}

static void hint_tests(void)
{
    hmi_ipc h;
    char sp[400], rp[400], hp[400], big[400];
    struct stat sb;
    unsigned w;
    snprintf(sp, sizeof sp, "%s/hint/hmi/session", g_dir);
    snprintf(rp, sizeof rp, "%s/hint/hmi/request", g_dir);
    snprintf(hp, sizeof hp, "%s/hint/hmi-hint", g_dir);
    hmi_init(&h, sp, rp, 1000);
    hmi_set_hint_path(&h, hp);
    remove(hp);
    CHECK(hmi_timeout_ms(&h, 0) == 0, "hint path set: first check due at once");
    hmi_tick(&h, 100);
    CHECK(stat(sp, &sb) != 0 && hmi_timeout_ms(&h, 100) == 1000, "no hint: no file; next check after refresh_ms");
    put(hp, "hotspot=want\n");
    hmi_tick(&h, 600);
    CHECK(stat(sp, &sb) != 0, "not read before refresh_ms");
    hmi_tick(&h, 1100);
    CHECK(file_is(sp, "v=1\nhotspot=want\n") && h.on_disk, "hint without a session: a file v=1 + hotspot=want, no id");
    w = h.writes;
    hmi_tick(&h, 2100);
    CHECK(h.writes == w + 1 && file_is(sp, "v=1\nhotspot=want\n"), "refreshed every refresh_ms");
    put(hp, "foo=bar\nhotspot=on\n\nhotspot=want\r\n");
    hmi_tick(&h, 3100);
    CHECK(file_is(sp, "v=1\nhotspot=want\n") && h.hint_ignored == 2, "other lines ignored (%u), hotspot=want (CRLF) taken", h.hint_ignored);
    put(hp, "foo=bar\nhotspot=no\n");
    hmi_tick(&h, 4100);
    CHECK(stat(sp, &sb) != 0 && !h.on_disk, "no hotspot=want: the file without a session removed");
    memset(big, 'x', sizeof big);
    memcpy(big, "hotspot=want\n", 13);
    big[300] = 0;
    put(hp, big);
    hmi_tick(&h, 5100);
    CHECK(stat(sp, &sb) != 0, "a hint file over 256 bytes is ignored");
    /* with a session: the key in the session file */
    put(hp, "hotspot=want\n");
    hmi_new_id(&h, 6000);
    CHECK(hmi_publish(&h, HMI_OFFERED, "P", "aa:bb:cc:dd:ee:ff", "route=b", 6000) == 0 && file_has(sp, "state=offered\n") &&
              file_has(sp, "\nroute=b\nhotspot=want\n") && file_has(sp, "id="),
          "session: hotspot=want in the session file");
    CHECK(file_has(sp, "\nbt=AA:BB:CC:DD:EE:FF\nmodereq=prio\n"), "session: modereq=prio (the modes command takes the HMI's priority)");
    remove(hp);
    hmi_tick(&h, 6500);
    CHECK(file_has(sp, "hotspot=want"), "kept until the next refresh");
    hmi_tick(&h, 7000);
    CHECK(file_has(sp, "state=offered") && !file_has(sp, "hotspot"), "hint gone: the key is gone at the refresh");
    put(hp, "hotspot=want\n");
    hmi_tick(&h, 8000);
    CHECK(file_has(sp, "state=offered") && file_has(sp, "hotspot=want\n"), "hint back: the key back");
    hmi_clear(&h);
    CHECK(stat(sp, &sb) != 0 && hmi_timeout_ms(&h, 8100) == 0, "session end: session file removed, the hint file follows at once");
    hmi_tick(&h, 8100);
    CHECK(file_is(sp, "v=1\nhotspot=want\n"), "after the session: v=1 + hotspot=want again");
    hmi_close(&h);
    CHECK(stat(sp, &sb) != 0 && hmi_timeout_ms(&h, 9000) == -1, "exit: the file without a session removed");
    remove(hp);
    /* hint path empty: off */
    hmi_init(&h, sp, rp, 1000);
    hmi_set_hint_path(&h, "");
    put(hp, "hotspot=want\n");
    hmi_tick(&h, 100);
    CHECK(stat(sp, &sb) != 0 && hmi_timeout_ms(&h, 100) == -1, "empty hmi_hint_path: off");
    remove(hp);
}

/* the silence rule of the event channel (events.h) never cuts a phone call: either sign of one is enough, in the HMI's session only */
static void in_call_tests(void)
{
    static ap_media m;
    static ap_session s1, s2;
    memset(&m, 0, sizeof m);
    m.hmi_ss = &s1;
    CHECK(!media_in_call(&m, &s1), "call: none");
    m.modes.call = MODE_PHONE;
    CHECK(media_in_call(&m, &s1) && !media_in_call(&m, &s2), "call: the phone says so, for the HMI's session");
    m.modes.call = MODE_UNKNOWN;
    CHECK(!media_in_call(&m, &s1), "call: not reported yet");
    m.hau_kind[0] = HA_PHONE;
    m.hau_ss[0] = &s1;
    CHECK(media_in_call(&m, &s1), "call: a telephony stream is open");
    m.hau_kind[0] = HA_SPEECH;
    CHECK(!media_in_call(&m, &s1), "call: Siri is none");
}

int main(int argc, char **argv)
{
    char lp[600];
    if (argc != 5) {
        fprintf(stderr, "usage: test_media <dir> <clip 800x480> <clip 638x358 high> <stub dir>\n");
        return 2;
    }
    g_dir = argv[1];
    g_clip = argv[2];
    g_high = argv[3];
    g_stub = argv[4];
    if (pcrypto_init())
        return 2;
    snprintf(lp, sizeof lp, "%s/media.log", g_dir);
    wlcp_log_open(lp, 128 * 1024, WL_DEBUG, 0);
    h264_tests();
    if (g_s.n && g_h.n) {
        video_tests();
        video_file_tests();
        nvss_tests();
    }
    nvaudio_tests();
    voice_message_audio_tests();
    hid_tests();
    ctl_tests();
    modes_tests();
    in_call_tests();
    hmi_tests();
    hint_tests();
    hmi_retry_tests();
    hmi_audio_tests();
    softduck_unit_tests();
    softduck_media_tests();
    softduck_mixed_tests();
    softduck_audio_tests();
    prio_tests();
    mworker_tests();
    if (g_s.n)
        media_thread_tests();
    audio_port_tests();
    if (g_s.n) {
        stuck_tests();
        stale_tests();
        open_wait_tests();
        audio_stat_text_tests();
        stale_newer_stamp_tests();
        latency_tests();
        tick_release_tests();
        exit_tests();
    }
    tune_tests();
    statlog_tests();
    tlog_tests();
    tlog_order_tests();
    misc_tests();
    h264_free(&g_s);
    h264_free(&g_h);
    wlcp_log_close();
    T_DONE("test_media");
}
