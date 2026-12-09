/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Loop fuse, error cap and bounded close of sink_nvaudio / source_nvaudio against test/fake_nva.c, a stand-in that answers at
   once (it does not sleep a fragment like the K4525 library) and whose pcm_close can block.
     test_nvaudio <path of fake_nva.so>
   Real time (about 6 s): call counts over wall-clock windows, close durations. */
#include "nvaudio.h"
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void (*f_set)(int, int, unsigned, unsigned);
static void (*f_counts)(unsigned long *, unsigned long *, unsigned long *, unsigned long *);

static pthread_mutex_t log_mx = PTHREAD_MUTEX_INITIALIZER;
static unsigned log_n;
static char log_last[256];

static void on_log(const char *line)
{
    pthread_mutex_lock(&log_mx);
    log_n++;
    snprintf(log_last, sizeof log_last, "%s", line);
    pthread_mutex_unlock(&log_mx);
}

static unsigned logs(char *last, size_t cap)
{
    unsigned n;
    pthread_mutex_lock(&log_mx);
    n = log_n;
    if (last) snprintf(last, cap, "%s", log_last);
    pthread_mutex_unlock(&log_mx);
    return n;
}

static void log_reset(void)
{
    pthread_mutex_lock(&log_mx);
    log_n = 0;
    log_last[0] = 0;
    pthread_mutex_unlock(&log_mx);
}

static void ms_sleep(unsigned ms)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&ts, &ts) != 0) {}
}

static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static unsigned long writes(void) { unsigned long w, r, o, c; f_counts(&w, &r, &o, &c); return w; }
static unsigned long reads(void) { unsigned long w, r, o, c; f_counts(&w, &r, &o, &c); return r; }
static unsigned long closes(void) { unsigned long w, r, o, c; f_counts(&w, &r, &o, &c); return c; }

static int16_t pcm[48000 * 2];

static audio_sink *open_sink(const char *lib, unsigned ring_ms)
{
    struct sink_nvaudio_cfg nc;
    char err[120] = "";
    audio_sink *s;
    memset(&nc, 0, sizeof nc);
    nc.lib = lib;
    nc.connection = "MPL5";
    nc.ring_ms = ring_ms;
    s = sink_nvaudio_open(&nc, err, sizeof err);
    CHECK(s != NULL, "sink_nvaudio_open: %s", err);
    return s;
}

/* INACTIVE (and TIMEOUT) answered at once, forever: the threads must not spin */
static void t_inactive_no_spin(const char *lib)
{
    audio_sink *s;
    audio_source *src;
    struct sink_nvaudio_stats st;
    struct source_nvaudio_stats ss;
    char err[120] = "";
    unsigned long a, b;
    long t;
    int k;
    f_set(4, 4, 0, 0);
    s = open_sink(lib, 2000);
    if (!s) return;
    /* 1.5 s of audio waiting: without the fuse the writer would burn through all 281 fragments within microseconds */
    for (k = 0; k < 3; k++) sink_write(s, pcm, 24000, 48000, 2, 0);
    ms_sleep(30);
    a = writes();
    ms_sleep(300);
    b = writes();
    sink_nvaudio_get_stats(s, &st);
    printf("inactive sink: %lu writes in 300 ms (inactive %llu, failed %d)\n", b - a, (unsigned long long)st.inactive, st.failed);
    CHECK(b - a < 30 && st.inactive > 0 && !st.failed, "inactive sink: %lu writes in 300 ms (a spin would be hundreds)", b - a);
    t = now_ms();
    sink_close(s);
    t = now_ms() - t;
    CHECK(t < 100, "inactive sink: close interrupts the fuse sleep (%ld ms)", t);

    src = source_nvaudio_open(lib, "MIC1", 0, err, sizeof err);
    CHECK(src != NULL, "source open: %s", err);
    if (!src) return;
    ms_sleep(30);
    a = reads();
    ms_sleep(300);
    b = reads();
    source_nvaudio_get_stats(src, &ss);
    printf("inactive mic: %lu reads in 300 ms\n", b - a);
    CHECK(b - a < 30 && ss.inactive > 0 && !ss.failed, "inactive mic: %lu reads in 300 ms (a spin would be millions)", b - a);
    f_set(0, 3, 0, 0); /* instant TIMEOUT: same bound */
    ms_sleep(30);
    a = reads();
    ms_sleep(300);
    b = reads();
    source_nvaudio_get_stats(src, &ss);
    CHECK(b - a < 30 && ss.timeouts > 0 && !ss.failed, "instant timeout mic: %lu reads in 300 ms", b - a);
    t = now_ms();
    src->close(src);
    t = now_ms() - t;
    CHECK(t < 100, "mic: close interrupts the fuse sleep (%ld ms)", t);
    CHECK(logs(NULL, 0) == 0, "inactive / timeout: nothing logged, nothing given up");
}

/* errors that each take longer than half a fragment (the fuse does not sleep): the error cap gives the channel up */
static void t_error_flood(const char *lib)
{
    audio_sink *s;
    audio_source *src;
    struct sink_nvaudio_stats st;
    struct source_nvaudio_stats ss;
    char err[120] = "", last[256];
    long t0;
    log_reset();
    f_set(1, 1, 3000, 0); /* sink: 256 frames at 48 kHz = 5.3 ms, 3 ms calls */
    s = open_sink(lib, 2000);
    if (!s) return;
    memset(&st, 0, sizeof st);
    for (t0 = now_ms(); now_ms() - t0 < 2000;) {
        sink_write(s, pcm, 960, 48000, 2, 0);
        sink_nvaudio_get_stats(s, &st);
        if (st.failed) break;
        ms_sleep(10);
    }
    ms_sleep(200);
    sink_nvaudio_get_stats(s, &st);
    CHECK(st.failed == 1 && st.errors >= 50 && st.errors < 60, "error flood sink: given up (failed %d, errors %llu)", st.failed,
          (unsigned long long)st.errors);
    CHECK(sink_write(s, pcm, 960, 48000, 2, 0) == -1, "error flood sink: writes refused afterwards");
    CHECK(logs(last, sizeof last) == 1 && strstr(last, "MPL5 writer") && strstr(last, "given up"), "error flood sink: one log line (%u: %s)",
          logs(NULL, 0), last);
    sink_close(s);

    log_reset();
    f_set(1, 1, 12000, 0); /* mic: 320 frames at 16 kHz = 20 ms, 12 ms calls */
    src = source_nvaudio_open(lib, "MIC1", 0, err, sizeof err);
    CHECK(src != NULL, "source open: %s", err);
    if (!src) return;
    memset(&ss, 0, sizeof ss);
    for (t0 = now_ms(); now_ms() - t0 < 2000;) {
        source_nvaudio_get_stats(src, &ss);
        if (ss.failed) break;
        ms_sleep(20);
    }
    ms_sleep(100);
    source_nvaudio_get_stats(src, &ss);
    CHECK(ss.failed == 1 && ss.errors == 50, "error flood mic: given up (failed %d, errors %llu)", ss.failed, (unsigned long long)ss.errors);
    {
        int16_t b[320];
        b[0] = 1;
        CHECK(src->read(src, b, 320) == 320 && b[0] == 0, "error flood mic: silence afterwards");
    }
    CHECK(logs(last, sizeof last) == 1 && strstr(last, "MIC1 reader") && strstr(last, "given up"), "error flood mic: one log line (%s)", last);
    src->close(src);
}

/* pcm_close blocks for 3 s: close returns within ~500 ms, the threads finish and free themselves later */
static void t_blocking_close(const char *lib)
{
    audio_sink *s;
    audio_source *src;
    struct sink_nvaudio_stats st;
    char err[120] = "", last[256];
    unsigned long c0;
    long t, t2;
    log_reset();
    f_set(0, 0, 20000, 3000); /* writes / reads take a fragment-ish 20 ms, close 3 s */
    s = open_sink(lib, 500);
    src = source_nvaudio_open(lib, "MIC1", 0, err, sizeof err);
    CHECK(src != NULL, "source open: %s", err);
    if (!s || !src) return;
    sink_write(s, pcm, 2048, 48000, 2, 0);
    CHECK(sink_nvaudio_wait_idle(s, 2000) == 0, "blocking close: data written");
    sink_nvaudio_get_stats(s, &st);
    CHECK(st.opens == 1 && st.writes == 8, "blocking close: connection open (%llu writes)", (unsigned long long)st.writes);
    c0 = closes();
    t = now_ms();
    sink_close(s);
    t = now_ms() - t;
    t2 = now_ms();
    src->close(src);
    t2 = now_ms() - t2;
    printf("blocking close: sink %ld ms, mic %ld ms, detached %u\n", t, t2, nvaudio_detached_threads());
    CHECK(t >= 450 && t < 600 && t2 >= 450 && t2 < 600, "blocking close: returned within the limit (sink %ld ms, mic %ld ms)", t, t2);
    CHECK(nvaudio_detached_threads() == 2 && closes() == c0, "blocking close: two threads left detached, closes still running");
    CHECK(logs(last, sizeof last) == 2 && strstr(last, "MIC1 reader") && strstr(last, "detached"), "blocking close: one line each (%s)",
          last);
    for (t = now_ms(); now_ms() - t < 4000 && nvaudio_detached_threads();) ms_sleep(50);
    CHECK(nvaudio_detached_threads() == 0 && closes() == c0 + 2, "blocking close: the threads ended and freed themselves");
    CHECK(logs(NULL, 0) == 2, "blocking close: nothing more logged");
    /* the library is unloaded once the last thread is gone: a fresh open works */
    f_set(0, 0, 0, 0);
    s = open_sink(lib, 500);
    if (s) sink_close(s);
}

int main(int argc, char **argv)
{
    void *h;
    if (argc < 2) { fprintf(stderr, "usage: test_nvaudio <fake_nva.so>\n"); return 2; }
    h = dlopen(argv[1], RTLD_NOW);
    if (!h) { printf("FAIL: %s not loaded\n", argv[1]); return 1; }
    {
        void *p = dlsym(h, "fake_nva_set"), *q = dlsym(h, "fake_nva_counts");
        if (!p || !q) { printf("FAIL: control symbols missing\n"); return 1; }
        memcpy(&f_set, &p, sizeof p);
        memcpy(&f_counts, &q, sizeof q);
    }
    nvaudio_set_log(on_log);
    t_inactive_no_spin(argv[1]);
    t_error_flood(argv[1]);
    t_blocking_close(argv[1]);
    nvaudio_set_log(NULL);
    dlclose(h);
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
