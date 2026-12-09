/* SPDX-License-Identifier: GPL-3.0-or-later */
/* libnvaudio sink and microphone source, see nvaudio.h (ABI, the reason for the threads, the loop fuse and the bounded close). */
#include "nvaudio.h"
#include "resample.h"
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#ifdef __QNX__
#include <sched.h>
#endif
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void *g_lib;
static unsigned g_refs;
static struct nvaudio_api g_api;
static pthread_mutex_t g_lib_mx = PTHREAD_MUTEX_INITIALIZER;
static nvaudio_log_fn g_log;           /* NULL = stderr */
static unsigned g_detached;            /* threads left running by a close that hit its time limit */

static int sym(const char *name, void *fp, size_t fpsize, int required, char *err, size_t errcap)
{
    void *p = dlsym(g_lib, name);
    if (!p) {
        if (required)
            snprintf(err, errcap, "nvaudio: symbol %s missing", name);
        return required ? -1 : 0;
    }
    memcpy(fp, &p, fpsize); /* object pointer -> function pointer without a cast ISO C forbids */
    return 0;
}

const struct nvaudio_api *nvaudio_load(const char *path, char *err, size_t errcap)
{
    const struct nvaudio_api *r = &g_api;
    pthread_mutex_lock(&g_lib_mx);
    if (g_lib) {
        g_refs++;
        goto out;
    }
    g_lib = dlopen(path && *path ? path : NVAUDIO_LIB_DEFAULT, RTLD_NOW);
    if (!g_lib) {
        snprintf(err, errcap, "nvaudio: library not loaded");
        r = NULL;
        goto out;
    }
    memset(&g_api, 0, sizeof g_api);
    if (sym("nvaudio_pcm_open", &g_api.pcm_open, sizeof g_api.pcm_open, 1, err, errcap) ||
        sym("nvaudio_pcm_info", &g_api.pcm_info, sizeof g_api.pcm_info, 1, err, errcap) ||
        sym("nvaudio_set_pcm_info", &g_api.set_pcm_info, sizeof g_api.set_pcm_info, 0, err, errcap) ||
        sym("nvaudio_create_metadata", &g_api.create_metadata, sizeof g_api.create_metadata, 0, err, errcap) ||
        sym("nvaudio_pcm_write", &g_api.pcm_write, sizeof g_api.pcm_write, 1, err, errcap) ||
        sym("nvaudio_pcm_read", &g_api.pcm_read, sizeof g_api.pcm_read, 1, err, errcap) ||
        sym("nvaudio_pcm_close", &g_api.pcm_close, sizeof g_api.pcm_close, 1, err, errcap)) {
        dlclose(g_lib);
        g_lib = NULL;
        memset(&g_api, 0, sizeof g_api);
        r = NULL;
        goto out;
    }
    g_refs = 1;
out:
    pthread_mutex_unlock(&g_lib_mx);
    return r;
}

void nvaudio_unload(void)
{
    pthread_mutex_lock(&g_lib_mx);
    if (g_lib && !--g_refs) {
        dlclose(g_lib);
        g_lib = NULL;
        memset(&g_api, 0, sizeof g_api);
    }
    pthread_mutex_unlock(&g_lib_mx);
}

/* one more reference for whoever already holds one (a cleanup thread) */
static void lib_ref(void)
{
    pthread_mutex_lock(&g_lib_mx);
    if (g_lib)
        g_refs++;
    pthread_mutex_unlock(&g_lib_mx);
}

void nvaudio_set_log(nvaudio_log_fn fn)
{
    pthread_mutex_lock(&g_lib_mx);
    g_log = fn;
    pthread_mutex_unlock(&g_lib_mx);
}

unsigned nvaudio_detached_threads(void)
{
    unsigned n;
    pthread_mutex_lock(&g_lib_mx);
    n = g_detached;
    pthread_mutex_unlock(&g_lib_mx);
    return n;
}

static void detached_add(int d)
{
    pthread_mutex_lock(&g_lib_mx);
    g_detached = (unsigned)((int)g_detached + d);
    pthread_mutex_unlock(&g_lib_mx);
}

static void nva_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void nva_log(const char *fmt, ...)
{
    char line[200];
    nvaudio_log_fn fn;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_lib_mx);
    fn = g_log;
    pthread_mutex_unlock(&g_lib_mx);
    if (fn)
        fn(line);
    else
        fprintf(stderr, "%s\n", line);
}

/* ---- helpers ---- */

/* sample ring (int16), guarded by the owner's mutex */
typedef struct {
    int16_t *b;
    size_t cap, head, len;
} ring16;

static int ring_init(ring16 *r, size_t cap)
{
    r->b = malloc(cap * sizeof *r->b);
    r->cap = cap;
    r->head = r->len = 0;
    return r->b ? 0 : -1;
}

static void ring_drop(ring16 *r, size_t n)
{
    if (n > r->len)
        n = r->len;
    r->head = (r->head + n) % r->cap;
    r->len -= n;
}

/* returns the samples stored; drop_oldest makes room by discarding the oldest samples */
static size_t ring_push(ring16 *r, const int16_t *p, size_t n, int drop_oldest)
{
    size_t i, room;
    if (n > r->cap) {
        if (!drop_oldest)
            n = r->cap;
        else {
            p += n - r->cap;
            n = r->cap;
        }
    }
    room = r->cap - r->len;
    if (n > room) {
        if (drop_oldest)
            ring_drop(r, n - room);
        else
            n = room;
    }
    for (i = 0; i < n; i++)
        r->b[(r->head + r->len + i) % r->cap] = p[i];
    r->len += n;
    return n;
}

static size_t ring_pop(ring16 *r, int16_t *p, size_t n)
{
    size_t i;
    if (n > r->len)
        n = r->len;
    for (i = 0; i < n; i++)
        p[i] = r->b[(r->head + i) % r->cap];
    ring_drop(r, n);
    return n;
}

static void deadline_in(struct timespec *ts, unsigned ms)
{
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += (time_t)(ms / 1000u);
    ts->tv_nsec += (long)(ms % 1000u) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec++;
        ts->tv_nsec -= 1000000000L;
    }
}

/* explicit stack size: the writer keeps ~10 KB of buffers on its stack; QNX picks small defaults. With prio (QNX) the thread is
   created at that priority (explicit scheduling, the creator's policy): it never runs a moment at the creator's priority, which is
   the main loop's when a stream opens. The thread still sets its priority itself at start (nvaudio_thread_prio), for the record. */
static int start_thread(pthread_t *th, void *(*fn)(void *), void *arg, unsigned prio)
{
    pthread_attr_t at;
    int r;
    if (pthread_attr_init(&at) != 0)
        return -1;
    pthread_attr_setstacksize(&at, 128u * 1024u);
#ifdef __QNX__
    if (prio) {
        struct sched_param sp;
        int policy;
        if (pthread_getschedparam(pthread_self(), &policy, &sp) == 0) {
            sp.sched_priority = (int)prio;
            if (pthread_attr_setinheritsched(&at, PTHREAD_EXPLICIT_SCHED) || pthread_attr_setschedpolicy(&at, policy) ||
                pthread_attr_setschedparam(&at, &sp))
                pthread_attr_setinheritsched(&at, PTHREAD_INHERIT_SCHED);
        }
    }
#else
    (void)prio;
#endif
    r = pthread_create(th, &at, fn, arg);
    pthread_attr_destroy(&at);
    if (r && prio) /* a priority the system refuses: the thread starts inherited and its own request reports the failure */
        return start_thread(th, fn, arg, 0);
    return r ? -1 : 0;
}

int nvaudio_thread_prio(unsigned prio, int *errnum)
{
    if (errnum)
        *errnum = 0;
    if (!prio)
        return NVA_PRIO_NONE;
#ifdef __QNX__
    {
        struct sched_param sp;
        int policy, r = pthread_getschedparam(pthread_self(), &policy, &sp);
        if (!r) {
            sp.sched_priority = (int)prio;
            r = pthread_setschedparam(pthread_self(), policy, &sp);
        }
        if (r) {
            if (errnum)
                *errnum = r;
            return NVA_PRIO_FAILED;
        }
        return NVA_PRIO_SET;
    }
#else
    return NVA_PRIO_IGNORED;
#endif
}

int nvaudio_format_parse(const char *name)
{
    static const char *const n[] = {"auto", "lib", "source", "wide", "wide24"};
    int i;
    for (i = 0; name && i < (int)(sizeof n / sizeof n[0]); i++)
        if (!strcmp(name, n[i]))
            return i;
    return -1;
}

const char *nvaudio_format_name(int fmt)
{
    static const char *const n[] = {"auto", "lib", "source", "wide", "wide24"};
    return fmt >= 0 && fmt < (int)(sizeof n / sizeof n[0]) ? n[fmt] : "?";
}

const char *nvaudio_prio_text(int status)
{
    return status == NVA_PRIO_SET ? "set" : status == NVA_PRIO_FAILED ? "failed" : status == NVA_PRIO_IGNORED ? "ignored on this system"
                                                                                                         : "not asked";
}

static uint64_t mono_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static uint64_t mono_ms(void) { return mono_us() / 1000u; }

/* Waits on cv (mx held by the caller) until *flag is set or ms have passed on the monotonic clock. The condition variable runs on
   CLOCK_REALTIME (QNX 6.5 and macOS have no pthread_condattr_setclock in common use), so the wait is cut into 20 ms slices and the
   end is taken from CLOCK_MONOTONIC: a jump of the wall clock costs at most one slice. Returns *flag. */
static int wait_flag(pthread_mutex_t *mx, pthread_cond_t *cv, const int *flag, unsigned ms)
{
    uint64_t end = mono_us() + (uint64_t)ms * 1000u;
    (void)mx;
    while (!*flag) {
        uint64_t now = mono_us();
        struct timespec ts;
        unsigned left;
        if (now >= end)
            break;
        left = (unsigned)((end - now + 999u) / 1000u);
        deadline_in(&ts, left < 20u ? left : 20u);
        pthread_cond_timedwait(cv, mx, &ts);
    }
    return *flag;
}

/* ---- loop fuse (both threads) ----
   The thread never relies on the library sleeping: a call that comes back with a status other than OK in less than half a
   fragment time is followed by a sleep of one fragment, doubling up to NVA_BACKOFF_MAX_MS while it repeats, reset by the first OK.
   The sleep ends early on stop. Hard cap: NVA_ERR_CAP errors (status other than OK, TIMEOUT and INACTIVE) within one
   second and the thread gives the channel up (checked before the writer's reopen after NVA_MAX_FAILS consecutive errors: a fast
   flood gives up, a slow persistent failure reopens the connection once a second). TIMEOUT (queue full / empty) and INACTIVE (no route: the microphone outside a call,
   a sink before its route opens) are normal states that can last the whole session; the fuse bounds their CPU to a few calls per
   second, and giving up on them would lose the audio once the route comes. */
#define NVA_BACKOFF_MAX_MS 500u
#define NVA_ERR_CAP 50u              /* errors per second before the channel is given up */
#define NVA_CLOSE_MS 500u            /* close waits this long for its thread, then leaves it detached */
#define NVA_TIMEOUT_TRIES 8u         /* writes of one fragment that time out before it is dropped (~8 x 30 ms) */

struct nva_fuse {
    unsigned frag_us;                /* one fragment */
    unsigned backoff_ms;             /* next sleep after a fast failure, 0 = one fragment */
    uint64_t win_us;                 /* start of the current one-second error window */
    unsigned win_errs, last_errs;
};

static void fuse_init(struct nva_fuse *f, unsigned frames, unsigned rate)
{
    memset(f, 0, sizeof *f);
    f->frag_us = rate ? (unsigned)((uint64_t)frames * 1000000u / rate) : 5000u;
    if (f->frag_us < 1000u)
        f->frag_us = 1000u;
}

static void fuse_ok(struct nva_fuse *f) { f->backoff_ms = 0; }

/* after a call with status st that started at t0. Sleeps (on cv, ending early when *stop is set) when the call came back in less
   than half a fragment. Returns 1 when the error cap is exceeded: the caller gives up the channel. */
static int fuse_fail(struct nva_fuse *f, int st, uint64_t t0, pthread_mutex_t *mx, pthread_cond_t *cv, const int *stop)
{
    uint64_t now = mono_us();
    if (st != NVA_E_TIMEOUT && st != NVA_E_INACTIVE) {
        if (now - f->win_us >= 1000000u) {
            f->win_us = now;
            f->win_errs = 0;
        }
        if (++f->win_errs >= NVA_ERR_CAP) {
            f->last_errs = f->win_errs;
            return 1;
        }
    }
    if (now - t0 < f->frag_us / 2u) {
        unsigned ms = f->backoff_ms ? f->backoff_ms : (f->frag_us + 999u) / 1000u;
        pthread_mutex_lock(mx);
        wait_flag(mx, cv, stop, ms);
        pthread_mutex_unlock(mx);
        f->backoff_ms = ms * 2u > NVA_BACKOFF_MAX_MS ? NVA_BACKOFF_MAX_MS : ms * 2u;
    }
    return 0;
}

/* a connection handle closed off the caller's thread (open failed half way): the thread owns a library reference */
struct bg_close {
    const struct nvaudio_api *api;
    void *pcm;
};

static void *bg_close_thread(void *arg)
{
    struct bg_close *b = arg;
    b->api->pcm_close(b->pcm);
    free(b);
    nvaudio_unload();
    detached_add(-1);
    return NULL;
}

static void close_in_background(const struct nvaudio_api *api, void *pcm)
{
    struct bg_close *b = malloc(sizeof *b);
    pthread_t th;
    if (b) {
        b->api = api;
        b->pcm = pcm;
        lib_ref();
        detached_add(1);
        if (start_thread(&th, bg_close_thread, b, 0) == 0) {
            pthread_detach(th);
            return;
        }
        detached_add(-1);
        nvaudio_unload();
        free(b);
    }
    api->pcm_close(pcm); /* no thread: inline as the last resort */
}

/* ---- sink ----
   Ownership: the sink object is the writer thread's heap context too. The thread opens, writes and closes the connection (every
   pcm_close runs on it). nva_close sets stop and waits NVA_CLOSE_MS for the thread's done flag; when it comes, the thread is
   joined and the object freed. Otherwise the object is marked orphaned under the mutex and the thread detached: the thread frees
   the object (and drops its library reference) itself when it ends. done and orphaned are only touched under mx, so exactly one
   side frees. */
#define NVA_IN_CHUNK 256u          /* stream frames converted per step */
#define NVA_REOPEN_MS 1000u
#define NVA_MAX_FAILS 50u          /* consecutive failed writes before the connection is reopened */
#define NVA_MAX_OUT_CH 16u         /* widest connection we write (TDM slots) */

struct sink_nva {
    audio_sink base;
    const struct nvaudio_api *api;
    char conn[32];
    unsigned ring_ms, thread_prio;
    int format;                    /* NVA_FMT_* asked for (AUTO resolved) */
    pthread_t th;
    pthread_mutex_t mx;
    pthread_cond_t cv;             /* data / format / stop for the thread; idle for wait_idle; done for close */
    int started, stop, busy;
    int done, orphaned, failed;    /* thread ended; close gave up waiting; error cap hit (channel given up) */
    /* stream format as the loop writes it; gen counts changes */
    unsigned rate, ch, gen;
    int open_failed;               /* the thread could not open the connection for gen */
    char why_logged[160];          /* last open refusal written to the log (one line per distinct format and reason) */
    ring16 ring;
    struct sink_nvaudio_stats st;
};

/* writer thread state (thread-local, no lock) */
struct nva_conn {
    void *pcm;
    unsigned gen, rate, ch;        /* stream format of this connection */
    unsigned out_ch, out_size;     /* what goes into a fragment */
    unsigned spread_from;          /* >0: our resampler writes this many channels, nva_append spreads them over out_ch */
    int fmt;                       /* NVA_FMT_* in use; WIDE24 puts 24-bit samples right-justified into a 4-byte slot */
    size_t frag_bytes;
    resampler rs;
    int own_rs;
    uint8_t meta[NVA_METADATA_SIZE];
    uint8_t *acc;                  /* fragment accumulator */
    size_t acc_len, acc_cap;
    unsigned fails;
    struct nva_fuse fz;
};

static void nva_conn_close(struct sink_nva *s, struct nva_conn *c)
{
    if (c->pcm)
        s->api->pcm_close(c->pcm); /* waits for the driver to empty the queue; on the writer thread only */
    free(c->acc);
    memset(c, 0, sizeof *c); /* the stats keep the format of the last connection */
}

/* opens the connection for (rate, ch) of the stream: 0 or -1 (closed again) */
static int nva_conn_open(struct sink_nva *s, struct nva_conn *c, unsigned gen, unsigned rate, unsigned ch)
{
    struct nvaudio_pcm_info in;
    unsigned frag_frames, conv = 0;
    const char *why = "open refused";
    int st, plain;
    memset(&in, 0, sizeof in);
    memset(c, 0, sizeof *c);
    c->gen = gen;
    c->rate = rate;
    c->ch = ch;
    st = s->api->pcm_open(&c->pcm, s->conn);
    if (st != NVA_OK || !c->pcm)
        goto fail;
    memset(&in, 0, sizeof in);
    st = s->api->pcm_info(c->pcm, &in);
    if (st != NVA_OK) {
        why = "connection info refused";
        goto fail;
    }
    if (in.read || !in.num_samples || !in.num_channels || !in.sample_rate || in.sample_size < 2 || in.sample_size > 4 ||
        in.num_channels > NVA_MAX_OUT_CH) {
        why = in.read ? "a capture connection" : "format not supported";
        goto fail;
    }
    frag_frames = in.num_samples;
    c->out_ch = in.num_channels;
    c->out_size = in.sample_size;
    c->fmt = s->format;
    plain = rate == in.sample_rate && ch == in.num_channels && in.sample_size == 2;
    if (!plain && s->api->set_pcm_info && ch <= in.num_channels && (rate != in.sample_rate || c->fmt == NVA_FMT_LIB)) {
        /* the library's converter (libairplay configure(): only for another input rate; NVA_FMT_LIB: for any other format too),
           16-bit input of the stream's channels */
        struct nvaudio_src_info si;
        struct nvaudio_pcm_info in2;
        si.sample_rate = rate;
        si.sample_size = 2;
        si.num_channels = ch;
        memset(&in2, 0, sizeof in2);
        if (s->api->set_pcm_info(c->pcm, &si) == NVA_OK && s->api->pcm_info(c->pcm, &in2) == NVA_OK && in2.num_samples) {
            frag_frames = in2.num_samples;   /* input frames per fragment now */
            c->out_ch = ch;
            c->out_size = 2;
            conv = 1;
            c->fmt = NVA_FMT_LIB;
        } else if (c->fmt == NVA_FMT_LIB) {
            /* a refused converter leaves the handle unconfigured (status 5/7 before any state); our own conversion instead */
            nva_log("nvaudio: %s: the library's converter refused for %u Hz %u ch 2 B into %u Hz %u ch %u B: our own conversion",
                    s->conn, rate, ch, in.sample_rate, in.num_channels, in.sample_size);
            c->fmt = NVA_FMT_WIDE;
        }
    } else if (c->fmt == NVA_FMT_LIB && !plain)
        c->fmt = NVA_FMT_WIDE;   /* no converter exported (or more stream channels than the connection): our own path below */
    if (!conv && !plain && c->fmt == NVA_FMT_SOURCE && in.asad_supported && s->api->create_metadata && ch <= in.num_channels) {
        /* the stream's own 16-bit samples in fragments of the connection's byte size, described by the metadata (nvaudio_play
           with a WAV at the connection's rate); our resampler only for another rate */
        size_t bytes = (size_t)in.num_samples * in.num_channels * in.sample_size;
        c->out_ch = ch;
        c->out_size = 2;
        frag_frames = (unsigned)(bytes / (2u * ch));
        if (rate != in.sample_rate) {
            resampler_init(&c->rs, rate, ch, in.sample_rate, ch);
            c->own_rs = 1;
            conv = 2;
        }
    } else if (!conv && !plain) {
        if (c->fmt == NVA_FMT_SOURCE) {
            nva_log("nvaudio: %s: unconverted stream samples need metadata (asad %u): our own conversion", s->conn,
                    (unsigned)in.asad_supported);
            c->fmt = NVA_FMT_WIDE;
        }
        if (c->fmt == NVA_FMT_WIDE24 && in.sample_size != 4)
            c->fmt = NVA_FMT_WIDE;   /* the 24-in-32 placement only exists in a 4-byte slot */
        /* our resampler writes at most two channels; a wider connection (TDM) gets them spread: channel k = stream channel k mod 2 */
        {
            unsigned rs_ch = in.num_channels > 2 ? 2u : in.num_channels;
            resampler_init(&c->rs, rate, ch, in.sample_rate, rs_ch);
            c->own_rs = 1;
            if (in.num_channels > 2)
                c->spread_from = rs_ch;
            conv = 2;
        }
    }
    if (in.asad_supported && s->api->create_metadata) {
        /* as libairplay createMetadata(channels, bits, rate): what the fragments carry */
        static const uint8_t mask[9] = {0, 0x20, 0xc0, 0xe0, 0xcc, 0xec, 0xfc, 0xef, 0xff};   /* nvaudio_play's table */
        struct nvaudio_source_info si;
        unsigned bits = c->out_size * 8u;
        if (c->fmt == NVA_FMT_WIDE24 && c->out_size == 4)
            bits = 24;
        memset(&si, 0, sizeof si);
        si.channel_mask = c->out_ch <= 8 ? mask[c->out_ch] : 0xff;
        si.codec = 1;
        si.bits = si.bits2 = (uint8_t)bits;
        si.sample_rate = conv == 1 ? rate : in.sample_rate;
        si.bitrate = c->out_ch * bits * si.sample_rate;
        if (s->api->create_metadata(c->pcm, &si, c->meta) != NVA_OK)
            memset(c->meta, 0, sizeof c->meta);
    }
    fuse_init(&c->fz, frag_frames, conv == 1 ? rate : in.sample_rate);
    c->frag_bytes = (size_t)frag_frames * c->out_ch * c->out_size;
    c->acc_cap = c->frag_bytes + (size_t)(NVA_IN_CHUNK * 8u + 16u) * c->out_ch * c->out_size;
    c->acc = malloc(c->acc_cap);
    if (!c->acc)
        goto fail;
    pthread_mutex_lock(&s->mx);
    s->st.opens++;
    s->st.native_rate = in.sample_rate;
    s->st.native_channels = in.num_channels;
    s->st.native_sample_size = in.sample_size;
    s->st.fragments = in.num_fragments;
    s->st.fragment_frames = frag_frames;
    s->st.converter = (int)conv;
    s->st.spread = c->spread_from ? 1 : 0;
    s->st.format = c->fmt;
    s->st.asad = in.asad_supported ? 1 : 0;
    pthread_mutex_unlock(&s->mx);
    if (!plain)
        nva_log("nvaudio: %s opened: connection %u Hz %u ch %u B, %u frames x %u, metadata %s; stream %u Hz %u ch, format %s: %s%s",
                s->conn, in.sample_rate, in.num_channels, in.sample_size, in.num_samples, in.num_fragments,
                in.asad_supported ? "yes" : "no", rate, ch, nvaudio_format_name(c->fmt),
                conv == 1 ? "the library's converter" : conv == 2 ? "our resampler" : "unconverted 16-bit samples",
                c->spread_from ? ", stereo spread over all channels" : "");
    return 0;
fail:
    if (c->pcm)
        s->api->pcm_close(c->pcm);
    c->pcm = NULL;
    {
        char line[160];
        int same;
        snprintf(line, sizeof line, "%s: connection %u Hz %u ch %u B, %u frames x %u, read %u; stream %u Hz %u ch (status %d)", why,
                 in.sample_rate, in.num_channels, in.sample_size, in.num_samples, in.num_fragments, (unsigned)in.read, rate, ch, st);
        pthread_mutex_lock(&s->mx);
        s->st.open_errors++;
        s->st.last_status = st;
        s->st.native_rate = in.sample_rate;   /* the refused format shows in the stats line too */
        s->st.native_channels = in.num_channels;
        s->st.native_sample_size = in.sample_size;
        same = !strcmp(s->why_logged, line);
        if (!same)
            snprintf(s->why_logged, sizeof s->why_logged, "%s", line);
        pthread_mutex_unlock(&s->mx);
        if (!same)
            nva_log("nvaudio: %s not opened, %s", s->conn, line);
    }
    return -1;
}

/* converted 16-bit samples -> fragment accumulator in the connection's sample size */
static void nva_put_sample(struct nva_conn *c, int16_t v16)
{
    if (c->out_size == 2) {
        memcpy(c->acc + c->acc_len, &v16, 2);
    } else if (c->out_size == 3) {   /* packed 24-bit, little endian */
        uint32_t v = (uint32_t)(uint16_t)v16 << 8;
        c->acc[c->acc_len] = (uint8_t)v;
        c->acc[c->acc_len + 1] = (uint8_t)(v >> 8);
        c->acc[c->acc_len + 2] = (uint8_t)(v >> 16);
    } else {
        int32_t v = c->fmt == NVA_FMT_WIDE24 ? (int32_t)v16 * 256 : (int32_t)((uint32_t)(uint16_t)v16 << 16);
        memcpy(c->acc + c->acc_len, &v, 4);
    }
    c->acc_len += c->out_size;
}

static void nva_append(struct nva_conn *c, const int16_t *p, size_t samples)
{
    size_t i;
    if (c->spread_from) {   /* samples = frames x spread_from: every out channel k gets p[k mod spread_from] */
        size_t f, frames = samples / c->spread_from;
        unsigned k;
        for (f = 0; f < frames; f++)
            for (k = 0; k < c->out_ch; k++)
                nva_put_sample(c, p[f * c->spread_from + k % c->spread_from]);
        return;
    }
    if (c->out_size == 2) {
        memcpy(c->acc + c->acc_len, p, samples * 2u);
        c->acc_len += samples * 2u;
        return;
    }
    for (i = 0; i < samples; i++)
        nva_put_sample(c, p[i]);
}

/* writes whole fragments from the accumulator; returns -1 when the connection should be reopened, -2 when the error cap was
   hit (the channel is given up) */
static int nva_flush(struct sink_nva *s, struct nva_conn *c)
{
    while (c->acc_len >= c->frag_bytes) {
        int st, quit;
        unsigned tries = 0;
        uint64_t t0;
        for (;;) {
            t0 = mono_us();
            st = s->api->pcm_write(c->pcm, c->acc, (uint32_t)c->frag_bytes, c->meta, NVA_IO_TIMEOUT_MS);
            if (st != NVA_E_TIMEOUT)
                break;
            pthread_mutex_lock(&s->mx); /* queue full: try the same fragment again, a bounded number of times */
            s->st.timeouts++;
            s->st.last_status = st;
            quit = s->stop || s->gen != c->gen;
            pthread_mutex_unlock(&s->mx);
            if (quit)
                return 0;
            fuse_fail(&c->fz, st, t0, &s->mx, &s->cv, &s->stop);
            if (++tries >= NVA_TIMEOUT_TRIES)
                break; /* the fragment is dropped below */
        }
        pthread_mutex_lock(&s->mx);
        s->st.last_status = st;
        if (st == NVA_OK) {
            s->st.writes++;
            c->fails = 0;
        } else if (st == NVA_E_INACTIVE) {
            s->st.inactive++;  /* no route yet: the fragment is dropped (realtime pace kept by the fuse or the library) */
            c->fails = 0;
        } else if (st != NVA_E_TIMEOUT) {
            s->st.errors++;
            c->fails++;
        }
        pthread_mutex_unlock(&s->mx);
        memmove(c->acc, c->acc + c->frag_bytes, c->acc_len - c->frag_bytes);
        c->acc_len -= c->frag_bytes;
        if (st == NVA_OK)
            fuse_ok(&c->fz);
        else if (st != NVA_E_TIMEOUT) {
            if (fuse_fail(&c->fz, st, t0, &s->mx, &s->cv, &s->stop))
                return -2;
            if (c->fails >= NVA_MAX_FAILS)
                return -1;
        }
    }
    return 0;
}

static void nva_free(struct sink_nva *s)
{
    pthread_cond_destroy(&s->cv);
    pthread_mutex_destroy(&s->mx);
    free(s->ring.b);
    nvaudio_unload();
    free(s);
}

static void *nva_thread(void *arg)
{
    struct sink_nva *s = arg;
    struct nva_conn c;
    int16_t in[NVA_IN_CHUNK * 2], out[NVA_IN_CHUNK * 8 * 2];
    uint64_t next_try = 0;
    int ps, pe, orphan;
    memset(&c, 0, sizeof c);
    ps = nvaudio_thread_prio(s->thread_prio, &pe); /* before any work; a failure only shows in the stats */
    pthread_mutex_lock(&s->mx);
    s->st.prio_status = ps;
    s->st.prio_errno = pe;
    for (;;) {
        unsigned gen, rate, ch;
        size_t got;
        int retry, fr;
        if (s->stop || s->failed)
            break;
        if (c.pcm && c.gen != s->gen) { /* format change: the old connection goes */
            pthread_mutex_unlock(&s->mx);
            nva_conn_close(s, &c);
            pthread_mutex_lock(&s->mx);
            next_try = 0;
            continue;
        }
        /* a failed open is retried every second even while write() refuses data */
        retry = !c.pcm && s->open_failed && mono_ms() >= next_try;
        if (!s->gen || (!s->ring.len && !retry)) {
            struct timespec ts;
            s->busy = 0;
            pthread_cond_broadcast(&s->cv);
            deadline_in(&ts, 200);
            pthread_cond_timedwait(&s->cv, &s->mx, &ts);
            continue;
        }
        s->busy = 1;
        gen = s->gen;
        rate = s->rate;
        ch = s->ch;
        if (!c.pcm) {
            int r = -1;
            if (mono_ms() >= next_try) {
                pthread_mutex_unlock(&s->mx);
                r = nva_conn_open(s, &c, gen, rate, ch); /* the loop may change the format meanwhile: checked above */
                pthread_mutex_lock(&s->mx);
                next_try = mono_ms() + NVA_REOPEN_MS;
            }
            if (gen == s->gen)
                s->open_failed = r != 0;
            if (r != 0) { /* no connection: what waits is dropped (it would only add latency) */
                s->st.dropped += s->ring.len / (s->ch ? s->ch : 1);
                ring_drop(&s->ring, s->ring.len);
                continue;
            }
            if (gen != s->gen)
                continue;
        }
        got = ring_pop(&s->ring, in, (size_t)NVA_IN_CHUNK * ch) / ch;
        s->st.frames += got;
        pthread_mutex_unlock(&s->mx);
        if (c.own_rs) {
            unsigned rch = c.spread_from ? c.spread_from : c.out_ch;
            size_t n = resampler_run(&c.rs, in, got, out, sizeof out / sizeof out[0] / rch);
            nva_append(&c, out, n * rch);
        } else
            nva_append(&c, in, got * ch);
        fr = nva_flush(s, &c);
        if (fr == -2) {
            pthread_mutex_lock(&s->mx);
            s->failed = 1;
            s->st.failed = 1;
            s->st.dropped += s->ring.len / (s->ch ? s->ch : 1);
            ring_drop(&s->ring, s->ring.len);
            pthread_mutex_unlock(&s->mx);
            nva_log("nvaudio: %s writer: %u errors within 1 s (last status %d): channel given up", s->conn, c.fz.last_errs,
                    s->st.last_status);
        } else if (fr != 0) {
            nva_conn_close(s, &c);
            next_try = mono_ms() + NVA_REOPEN_MS;
        }
        pthread_mutex_lock(&s->mx);
    }
    s->busy = 0;
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->mx);
    if (c.pcm)
        nva_conn_close(s, &c); /* may block in the driver's drain: only this thread waits */
    pthread_mutex_lock(&s->mx);
    s->done = 1;
    orphan = s->orphaned;
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->mx);
    if (orphan) { /* nva_close gave up waiting: the object is ours */
        nva_free(s);
        detached_add(-1);
    }
    return NULL;
}

static int nva_write(audio_sink *b, const int16_t *pcm, size_t frames, unsigned rate, unsigned ch, int64_t due)
{
    struct sink_nva *s = (struct sink_nva *)b;
    size_t stored;
    int r = 0;
    (void)due; /* the relay hands PCM over when it is due; the library's queue paces from here */
    if (!rate || !ch || ch > 2)
        return -1;
    pthread_mutex_lock(&s->mx);
    if (s->failed) {
        s->st.dropped += frames;
        pthread_mutex_unlock(&s->mx);
        return -1;
    }
    if (rate != s->rate || ch != s->ch || !s->gen) {
        s->st.dropped += s->ring.len / (s->ch ? s->ch : 1);
        ring_drop(&s->ring, s->ring.len);
        s->rate = rate;
        s->ch = ch;
        s->gen++;
        s->open_failed = 0;
    }
    if (s->open_failed) {
        s->st.dropped += frames;
        r = -1;
    } else {
        stored = ring_push(&s->ring, pcm, frames * ch, 0) / ch;
        s->st.dropped += frames - stored;
        if (stored < frames)
            r = -1;
    }
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->mx);
    return r;
}

/* never blocks longer than NVA_CLOSE_MS (+ one wait slice) */
static void nva_close(audio_sink *b)
{
    struct sink_nva *s = (struct sink_nva *)b;
    pthread_t th;
    char conn[sizeof s->conn];
    if (!s->started) {
        nva_free(s);
        return;
    }
    pthread_mutex_lock(&s->mx);
    s->stop = 1;
    pthread_cond_broadcast(&s->cv);
    if (wait_flag(&s->mx, &s->cv, &s->done, NVA_CLOSE_MS)) {
        pthread_mutex_unlock(&s->mx);
        pthread_join(s->th, NULL); /* done is set as the thread's last step: returns at once */
        nva_free(s);
        return;
    }
    th = s->th;
    memcpy(conn, s->conn, sizeof conn);
    s->orphaned = 1;
    detached_add(1);
    pthread_mutex_unlock(&s->mx); /* from here on s belongs to the thread */
    pthread_detach(th);
    nva_log("nvaudio: %s writer did not end within %u ms (library close blocks): left detached", conn, NVA_CLOSE_MS);
}

static const struct audio_sink_ops nva_ops = {nva_write, NULL, NULL, nva_close};

audio_sink *sink_nvaudio_open(const struct sink_nvaudio_cfg *cfg, char *err, size_t errcap)
{
    struct sink_nva *s;
    const struct nvaudio_api *api;
    if (!cfg->connection || !*cfg->connection || strlen(cfg->connection) >= sizeof s->conn) {
        snprintf(err, errcap, "nvaudio: bad connection name");
        return NULL;
    }
    api = nvaudio_load(cfg->lib, err, errcap);
    if (!api)
        return NULL;
    s = calloc(1, sizeof *s);
    if (!s) {
        nvaudio_unload();
        snprintf(err, errcap, "nvaudio: out of memory");
        return NULL;
    }
    s->api = api;
    strcpy(s->conn, cfg->connection);
    s->ring_ms = cfg->ring_ms ? cfg->ring_ms : 500u;
    s->thread_prio = cfg->thread_prio;
    s->format = cfg->format == NVA_FMT_AUTO ? NVA_FMT_LIB : cfg->format;
    s->base.ops = &nva_ops;
    pthread_mutex_init(&s->mx, NULL);
    pthread_cond_init(&s->cv, NULL);
    if (ring_init(&s->ring, (size_t)48000u * 2u * s->ring_ms / 1000u + 2u) != 0 || start_thread(&s->th, nva_thread, s, s->thread_prio) != 0) {
        snprintf(err, errcap, "nvaudio: %s", s->ring.b ? "writer thread not started" : "out of memory");
        nva_close(&s->base);
        return NULL;
    }
    s->started = 1;
    return &s->base;
}

void sink_nvaudio_get_stats(const audio_sink *b, struct sink_nvaudio_stats *out)
{
    struct sink_nva *s = (struct sink_nva *)(uintptr_t)b;
    pthread_mutex_lock(&s->mx);
    *out = s->st;
    pthread_mutex_unlock(&s->mx);
}

int sink_nvaudio_wait_idle(audio_sink *b, unsigned timeout_ms)
{
    struct sink_nva *s = (struct sink_nva *)b;
    struct timespec ts;
    int r = 0;
    deadline_in(&ts, timeout_ms);
    pthread_mutex_lock(&s->mx);
    while (s->ring.len || s->busy) {
        pthread_cond_broadcast(&s->cv);
        if (pthread_cond_timedwait(&s->cv, &s->mx, &ts) == ETIMEDOUT) {
            r = (s->ring.len || s->busy) ? -1 : 0;
            break;
        }
    }
    pthread_mutex_unlock(&s->mx);
    return r;
}

/* ---- microphone source ----
   Same ownership as the sink: the reader thread closes the connection itself; snva_close waits NVA_CLOSE_MS, then leaves the
   object to the thread. */
struct source_nva {
    audio_source base;
    const struct nvaudio_api *api;
    void *pcm;
    char conn[32];
    pthread_t th;
    pthread_mutex_t mx;
    pthread_cond_t cv;             /* stop for the thread's sleeps; done for close */
    int started, stop, done, orphaned;
    unsigned sample_size, thread_prio, frag_frames;
    size_t frag_bytes;
    ring16 ring;
    struct source_nvaudio_stats st;
};

static void snva_free(struct source_nva *s)
{
    pthread_cond_destroy(&s->cv);
    pthread_mutex_destroy(&s->mx);
    free(s->ring.b);
    nvaudio_unload();
    free(s);
}

static void *snva_thread(void *arg)
{
    struct source_nva *s = arg;
    uint8_t *buf = malloc(s->frag_bytes);
    int16_t *pcm = malloc(s->frag_bytes); /* >= the 16-bit samples of a fragment */
    size_t samples = s->frag_bytes / s->sample_size, i;
    struct nva_fuse fz;
    int orphan, pe, ps = nvaudio_thread_prio(s->thread_prio, &pe);
    fuse_init(&fz, s->frag_frames, s->base.rate);
    pthread_mutex_lock(&s->mx);
    s->st.prio_status = ps;
    s->st.prio_errno = pe;
    pthread_mutex_unlock(&s->mx);
    for (;;) {
        int st, stop;
        uint64_t t0;
        pthread_mutex_lock(&s->mx);
        stop = s->stop || !buf || !pcm;
        pthread_mutex_unlock(&s->mx);
        if (stop)
            break;
        t0 = mono_us();
        st = s->api->pcm_read(s->pcm, buf, (uint32_t)s->frag_bytes, NVA_IO_TIMEOUT_MS);
        if (st == NVA_OK) {
            if (s->sample_size == 2)
                memcpy(pcm, buf, samples * 2u);
            else
                for (i = 0; i < samples; i++) {
                    int32_t v;
                    memcpy(&v, buf + i * 4u, 4);
                    pcm[i] = (int16_t)(v >> 16);
                }
        }
        pthread_mutex_lock(&s->mx);
        s->st.last_status = st;
        if (st == NVA_OK) {
            size_t room = s->ring.cap - s->ring.len;
            if (samples > room)
                s->st.overflow += (samples - room) / s->base.channels;
            ring_push(&s->ring, pcm, samples, 1); /* the freshest audio counts for the uplink */
            s->st.reads++;
            s->st.frames += samples / s->base.channels;
        } else if (st == NVA_E_TIMEOUT)
            s->st.timeouts++;
        else if (st == NVA_E_INACTIVE)
            s->st.inactive++;
        else
            s->st.errors++;
        pthread_mutex_unlock(&s->mx);
        if (st == NVA_OK)
            fuse_ok(&fz);
        else if (fuse_fail(&fz, st, t0, &s->mx, &s->cv, &s->stop)) {
            pthread_mutex_lock(&s->mx);
            s->st.failed = 1;
            pthread_mutex_unlock(&s->mx);
            nva_log("nvaudio: %s reader: %u errors within 1 s (last status %d): channel given up", s->conn, fz.last_errs, st);
            break;
        }
    }
    free(buf);
    free(pcm);
    if (s->pcm)
        s->api->pcm_close(s->pcm); /* on this thread only: may block */
    pthread_mutex_lock(&s->mx);
    s->pcm = NULL;
    s->done = 1;
    orphan = s->orphaned;
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->mx);
    if (orphan) {
        snva_free(s);
        detached_add(-1);
    }
    return NULL;
}

static long snva_read(audio_source *b, int16_t *pcm, size_t frames)
{
    struct source_nva *s = (struct source_nva *)b;
    size_t want = frames * b->channels, got;
    pthread_mutex_lock(&s->mx);
    got = ring_pop(&s->ring, pcm, want);
    if (got < want) /* keep the pace: silence for what has not arrived */
        s->st.underrun += (want - got) / b->channels;
    pthread_mutex_unlock(&s->mx);
    memset(pcm + got, 0, (want - got) * sizeof *pcm);
    return (long)frames;
}

static void snva_close(audio_source *b)
{
    struct source_nva *s = (struct source_nva *)b;
    pthread_t th;
    char conn[sizeof s->conn];
    if (!s->started) {
        if (s->pcm)
            close_in_background(s->api, s->pcm); /* open failed half way: not on the caller's thread either */
        snva_free(s);
        return;
    }
    pthread_mutex_lock(&s->mx);
    s->stop = 1;
    pthread_cond_broadcast(&s->cv);
    if (wait_flag(&s->mx, &s->cv, &s->done, NVA_CLOSE_MS)) {
        pthread_mutex_unlock(&s->mx);
        pthread_join(s->th, NULL);
        snva_free(s);
        return;
    }
    th = s->th;
    memcpy(conn, s->conn, sizeof conn);
    s->orphaned = 1;
    detached_add(1);
    pthread_mutex_unlock(&s->mx); /* from here on s belongs to the thread */
    pthread_detach(th);
    nva_log("nvaudio: %s reader did not end within %u ms (library close blocks): left detached", conn, NVA_CLOSE_MS);
}

audio_source *source_nvaudio_open(const char *lib, const char *connection, unsigned thread_prio, char *err, size_t errcap)
{
    struct source_nva *s;
    struct nvaudio_pcm_info in;
    const struct nvaudio_api *api = nvaudio_load(lib, err, errcap);
    size_t cap;
    if (!api)
        return NULL;
    s = calloc(1, sizeof *s);
    if (!s) {
        nvaudio_unload();
        snprintf(err, errcap, "nvaudio: out of memory");
        return NULL;
    }
    s->api = api;
    s->thread_prio = thread_prio;
    pthread_mutex_init(&s->mx, NULL);
    pthread_cond_init(&s->cv, NULL);
    s->base.read = snva_read;
    s->base.close = snva_close;
    snprintf(s->conn, sizeof s->conn, "%s", connection ? connection : "");
    memset(&in, 0, sizeof in);
    if (!connection || api->pcm_open(&s->pcm, connection) != NVA_OK || !s->pcm) {
        snprintf(err, errcap, "nvaudio: capture connection not opened");
        s->pcm = NULL;
        snva_close(&s->base);
        return NULL;
    }
    if (api->pcm_info(s->pcm, &in) != NVA_OK || !in.read || !in.num_samples || !in.num_channels || in.num_channels > 2 ||
        !in.sample_rate || (in.sample_size != 2 && in.sample_size != 4)) {
        snprintf(err, errcap, "nvaudio: %s is not a 16/32-bit mono/stereo capture connection", connection);
        snva_close(&s->base);
        return NULL;
    }
    s->base.rate = in.sample_rate;
    s->base.channels = in.num_channels;
    s->sample_size = in.sample_size;
    s->frag_frames = in.num_samples;
    s->frag_bytes = (size_t)in.num_samples * in.num_channels * in.sample_size;
    cap = (size_t)in.sample_rate / 4u * in.num_channels; /* 250 ms */
    if (cap < 4u * in.num_samples * in.num_channels)
        cap = 4u * in.num_samples * in.num_channels;
    if (ring_init(&s->ring, cap) != 0 || start_thread(&s->th, snva_thread, s, s->thread_prio) != 0) {
        snprintf(err, errcap, "nvaudio: reader thread not started");
        snva_close(&s->base);
        return NULL;
    }
    s->started = 1;
    return &s->base;
}

void source_nvaudio_get_stats(const audio_source *b, struct source_nvaudio_stats *out)
{
    struct source_nva *s = (struct source_nva *)(uintptr_t)b;
    pthread_mutex_lock(&s->mx);
    *out = s->st;
    pthread_mutex_unlock(&s->mx);
}
