/* SPDX-License-Identifier: GPL-3.0-or-later */
/* video_nvss backend: H.264 on the CarPlay video layer through the unit's own NVIDIA libraries (libKD.so, libnvss_video.so,
 * loaded at run time), following unit/nvsstest. The call sequence and structure fields are protocol facts from a behaviour report
 * on a working implementation (private research notes; no code taken),
 * NOT verified on MU1161:
 *   open     kdInitializeNV (once per stream, kept until release), NvSSVideoOpen (24-byte parameters: +0 output device, +8 0x64,
 *            +9 0x01, +10 layer, +12 8), NvSSVideoStreamConfigure {w, h, fps as float}, NvSSVideoGetAttribs + SetAttribs with
 *            +8 = 1 and the source rectangle {0, 0, w, h} and the destination rectangle at +12. A failing NvSSVideoOpen means the
 *            decoder is held elsewhere (the reference's message: the wired CarPlay's dio_manager): VS_BUSY.
 *   decode   NvSSVideoDecode with a 24-byte descriptor {pointer, length, timestamp 0, +16 1 = picture / 0 = SPS/PPS} and 1000/fps;
 *            0x80000006 is retried 10 ms apart while less than NV_RETRY_BUDGET_MS (40 ms) passed since the first call: one
 *            frame blocks the loop for at most about 40 ms + one call (1000/fps), not 4 calls + 30 ms as before. Still
 *            0x80000006 at the end of the budget = VS_BACKLOG (video.c then drops pictures until the next IDR when it repeats)
 *   timing   the first kdInitializeNV, NvSSVideoOpen, NvSSVideoClose and kdTerminateNV of the process log their duration once
 *            each (how long the decoder calls block the main loop on the unit is not known yet)
 *   show     GetAttribs, +0x3D = 0 (not hidden), +0x3C = 1 (apply), SetAttribs; with dmdt = 1 also "dmdt dc CTX LAYER" and
 *            "dmdt sc 0 CTX" (default off: the HMI owns the display context, pitfall P7). dmdt is started with posix_spawn (no
 *            shell, no system(): airplayd has audio threads), stdin/out/err on /dev/null; the loop waits for it at most
 *            DMDT_WAIT_MS, a slower one is reaped later. Calls are queued (DMDT_QUEUE, in order) and run one after the other:
 *            a call that finds the previous dmdt still running waits in the queue and is started by the sink's tick from the
 *            video thread (every 20 ms while calls wait; review B N-R6: a slow "dc" never makes "sc 0 CTX" or the context restore
 *            be skipped); at destroy the queue gets at most DMDT_FLUSH_MS. dmdt runs at spawn_prio (QNX: the main loop's
 *            priority, set with POSIX_SPAWN_SETSCHEDPARAM), not at the video thread's. When the video thread did not end at
 *            exit, video_nvss_restore runs "sc 0 RESTORE" from the main loop
 *   attribs  NvSSVideoGetAttribs writes into a 64-byte buffer in the reference; MU1161 is not verified, so the buffer is 256
 *            bytes and bytes 64.. hold a canary checked after every call (logged once if the library wrote past 64)
 *   close    GetAttribs, +0x3C = 1, +0x3D = 1 (hide), SetAttribs, NvSSVideoClose; "dmdt sc 0 RESTORE" when we switched
 *   release  close, kdTerminateNV
 * Timestamps are 0, as the reference does by default (no late-frame drops inside NvSS). */
#include "video_sink.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __QNX__
#include <sched.h>
#endif

#include "tlog.h"
#include "wlcp_log.h"

typedef int (*f_kdinit)(void);
typedef void (*f_kdterm)(void);
typedef int (*f_open)(void **h, void *params);
typedef int (*f_h1)(void *h, void *p);
typedef int (*f_decode)(void *h, void *desc, unsigned ms);
typedef int (*f_close)(void *h);

/* decode descriptor: 24 bytes on the 32-bit unit (pointer +0, length +4, timestamp +8, flag +16) */
typedef struct {
    const uint8_t *p;
    uint32_t len;
    uint64_t ts;
    uint8_t picture;
} nv_desc;
#if defined(__arm__) /* the layout of the 32-bit unit (C99: a negative array size fails the build) */
typedef char nv_desc_layout_check[(sizeof(nv_desc) == 24 && offsetof(nv_desc, len) == 4 && offsetof(nv_desc, ts) == 8 &&
                                   offsetof(nv_desc, picture) == 16) ? 1 : -1];
#endif

#define NV_RETRY 0x80000006u
#define NV_RETRY_BUDGET_MS 40u
#define DMDT_WAIT_MS 250
#define DMDT_QUEUE 6
#define DMDT_FLUSH_MS 1000 /* exit: on top of the threads' stop (MEDIA_STOP_MS), inside the supervisor's 5 s */
#define ATTR_SIZE 256
#define ATTR_USED 64
#define ATTR_CANARY 0xa5


typedef struct {
    video_sink base;
    video_nvss_cfg c;
    void *lib_kd, *lib_ss;
    int loaded, load_failed;
    f_kdinit kd_init;
    f_kdterm kd_term;
    f_open open;
    f_h1 configure, get_attr, set_attr;
    f_decode decode;
    f_close close;
    int kd, opened, switched;
    void *h;
    video_format fmt;
    pid_t dmdt_pid;      /* a dmdt still running (not reaped) */
    struct {
        char a1[4];
        unsigned a2, a3;
        int n;
    } dq[DMDT_QUEUE];    /* dmdt calls waiting for the previous one */
    unsigned dqn;
    int attr_overrun_logged;
    unsigned timed; /* T_* bits: durations already logged */
    uint8_t attr[ATTR_SIZE];
} vnvss;
enum { T_INIT = 1, T_OPEN = 2, T_CLOSE = 4, T_TERM = 8 };

/* GetAttribs / SetAttribs with the canary behind the 64 bytes the reference uses */
static void attr_prepare(vnvss *v)
{
    memset(v->attr, 0, ATTR_USED);
    memset(v->attr + ATTR_USED, ATTR_CANARY, ATTR_SIZE - ATTR_USED);
}
static void attr_check(vnvss *v, const char *call)
{
    size_t i;
    for (i = ATTR_USED; i < ATTR_SIZE; i++)
        if (v->attr[i] != ATTR_CANARY) {
            if (!v->attr_overrun_logged)
                tlog(WL_ERROR, "video nvss: %s wrote past byte %u of the attribute buffer (at %u): the 64-byte layout of the "
                         "reference does not hold on this unit", call, ATTR_USED, (unsigned)i);
            v->attr_overrun_logged = 1;
            memset(v->attr + ATTR_USED, ATTR_CANARY, ATTR_SIZE - ATTR_USED);
            return;
        }
}

static int sym(void *lib, const char *n, void *fp, size_t fps)
{
    void *p = dlsym(lib, n);
    if (!p) {
        tlog(WL_ERROR, "video nvss: symbol %s missing", n);
        return -1;
    }
    memcpy(fp, &p, fps);
    return 0;
}

static void *open_lib(const char *cfg, const char *const *names)
{
    int i;
    if (cfg[0])
        return dlopen(cfg, RTLD_NOW);
    for (i = 0; names[i]; i++) {
        void *h = dlopen(names[i], RTLD_NOW);
        if (h)
            return h;
    }
    return NULL;
}

static int load(vnvss *v)
{
    static const char *const kd[] = {"libKD.so", "/mnt/app/armle/usr/lib/libKD.so", "/usr/lib/libKD.so", NULL};
    static const char *const ss[] = {"libnvss_video.so", "/mnt/app/armle/usr/lib/libnvss_video.so", "/usr/lib/libnvss_video.so",
                                     NULL};
    if (v->loaded)
        return 0;
    if (v->load_failed)
        return -1;
    v->lib_kd = open_lib(v->c.kd_lib, kd);
    v->lib_ss = open_lib(v->c.nvss_lib, ss);
    if (!v->lib_kd || !v->lib_ss || sym(v->lib_kd, "kdInitializeNV", &v->kd_init, sizeof v->kd_init) ||
        sym(v->lib_kd, "kdTerminateNV", &v->kd_term, sizeof v->kd_term) || sym(v->lib_ss, "NvSSVideoOpen", &v->open, sizeof v->open) ||
        sym(v->lib_ss, "NvSSVideoStreamConfigure", &v->configure, sizeof v->configure) ||
        sym(v->lib_ss, "NvSSVideoGetAttribs", &v->get_attr, sizeof v->get_attr) ||
        sym(v->lib_ss, "NvSSVideoSetAttribs", &v->set_attr, sizeof v->set_attr) ||
        sym(v->lib_ss, "NvSSVideoDecode", &v->decode, sizeof v->decode) || sym(v->lib_ss, "NvSSVideoClose", &v->close, sizeof v->close)) {
        tlog(WL_ERROR, "video nvss: %s not loaded: no picture on the unit", !v->lib_kd ? "libKD" : !v->lib_ss ? "libnvss_video" : "a symbol");
        v->load_failed = 1;
        return -1;
    }
    v->loaded = 1;
    return 0;
}

static uint64_t ms_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* 1 when the earlier dmdt has ended (or there is none) */
static int dmdt_reap(vnvss *v)
{
    int st;
    if (v->dmdt_pid <= 0)
        return 1;
    if (waitpid(v->dmdt_pid, &st, WNOHANG) == 0)
        return 0;
    v->dmdt_pid = 0;
    return 1;
}

/* the duration of a decoder call, logged the first time only */
static void timed(vnvss *v, unsigned bit, const char *call, uint64_t start)
{
    if (v->timed & bit)
        return;
    v->timed |= bit;
    tlog(WL_INFO, "video nvss: %s took %llu ms (first call, logged once)", call, (unsigned long long)(ms_now() - start));
}

/* "dmdt A B [C]" without a shell; waits at most DMDT_WAIT_MS. Returns the pid of a dmdt still running (0 = ended or not
   started). Spawned from the video thread, which blocks every signal and may run at a high priority: dmdt starts with no signal
   blocked and (QNX) at spawn_prio. */
static pid_t dmdt_spawn_wait(const video_nvss_cfg *c, const char *a1, unsigned a2, unsigned a3, int n)
{
    char s2[12], s3[12];
    char *argv[5];
    char *envp[] = {"IPL_CONFIG_DIR=/etc/eso/production", "LD_LIBRARY_PATH=/mnt/app/eso/lib:/eso/lib:/mnt/app/armle/lib:/lib:/usr/lib",
                    NULL};
    posix_spawn_file_actions_t fa;
    pid_t pid;
    int r, st = 0;
    uint64_t end;
    const char *tool = c->dmdt_path[0] ? c->dmdt_path
                     : access("/mnt/app/eso/bin/apps/dmdt", X_OK) == 0 ? "/mnt/app/eso/bin/apps/dmdt" : "/eso/bin/apps/dmdt";
    snprintf(s2, sizeof s2, "%u", a2);
    snprintf(s3, sizeof s3, "%u", a3);
    argv[0] = (char *)(uintptr_t)tool;
    argv[1] = (char *)(uintptr_t)a1;
    argv[2] = s2;
    argv[3] = n > 2 ? s3 : NULL;
    argv[4] = NULL;
    if (posix_spawn_file_actions_init(&fa)) {
        tlog(WL_WARN, "video nvss: dmdt %s not started", a1);
        return 0;
    }
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    {
        posix_spawnattr_t sa;
        sigset_t none;
        short flags = POSIX_SPAWN_SETSIGMASK;
        int have = posix_spawnattr_init(&sa) == 0;
        sigemptyset(&none);
        if (have && posix_spawnattr_setsigmask(&sa, &none)) {
            posix_spawnattr_destroy(&sa);
            have = 0;
        }
#ifdef __QNX__
        if (have && c->spawn_prio) {
            struct sched_param sp;
            memset(&sp, 0, sizeof sp);
            sp.sched_priority = (int)c->spawn_prio;
            if (posix_spawnattr_setschedparam(&sa, &sp) == 0)
                flags |= POSIX_SPAWN_SETSCHEDPARAM;
        }
#endif
        if (have && posix_spawnattr_setflags(&sa, flags)) {
            posix_spawnattr_destroy(&sa);
            have = 0;
        }
        r = posix_spawn(&pid, tool, &fa, have ? &sa : NULL, argv, envp);
        if (have)
            posix_spawnattr_destroy(&sa);
    }
    posix_spawn_file_actions_destroy(&fa);
    if (r) {
        tlog(WL_WARN, "video nvss: dmdt %s %s not started (error %d)", a1, s2, r);
        return 0;
    }
    end = ms_now() + DMDT_WAIT_MS;
    for (;;) {
        pid_t w = waitpid(pid, &st, WNOHANG);
        if (w == pid || (w < 0 && errno != EINTR)) {
            tlog(WL_INFO, "video nvss: dmdt %s %s%s%s -> %d", a1, s2, n > 2 ? " " : "", n > 2 ? s3 : "",
                     w == pid && WIFEXITED(st) ? WEXITSTATUS(st) : -1);
            return 0;
        }
        if (ms_now() >= end) {
            tlog(WL_WARN, "video nvss: dmdt %s %s still runs after %d ms, reaped later", a1, s2, DMDT_WAIT_MS);
            return pid;
        }
        {
            struct timespec ts = {0, 5000000L};
            nanosleep(&ts, NULL);
        }
    }
}

/* the previous one has ended */
static void dmdt_run(vnvss *v, const char *a1, unsigned a2, unsigned a3, int n)
{
    v->dmdt_pid = dmdt_spawn_wait(&v->c, a1, a2, a3, n);
}

void video_nvss_restore(const video_nvss_cfg *cfg)
{
    if (!cfg->dmdt)
        return;
    tlog(WL_WARN, "%s", "video nvss: display context restored from the main loop (the video thread did not end)");
    if (dmdt_spawn_wait(cfg, "sc", 0, cfg->dmdt_restore, 3) > 0) {
        /* left to init: the process ends now */
    }
}

/* run the queued calls in order while no earlier dmdt runs */
static void dmdt_pump(vnvss *v)
{
    while (v->dqn && dmdt_reap(v)) {
        char a1[4];
        unsigned a2 = v->dq[0].a2, a3 = v->dq[0].a3, k;
        int n = v->dq[0].n;
        memcpy(a1, v->dq[0].a1, sizeof a1);
        for (k = 1; k < v->dqn; k++)
            v->dq[k - 1] = v->dq[k];
        v->dqn--;
        dmdt_run(v, a1, a2, a3, n);
    }
}

/* queue "dmdt A B [C]" and start what can start now */
static void dmdt(vnvss *v, const char *a1, unsigned a2, unsigned a3, int n)
{
    if (v->dqn == DMDT_QUEUE) {
        tlog(WL_WARN, "video nvss: dmdt queue full, the oldest call (%s %u) dropped", v->dq[0].a1, v->dq[0].a2);
        memmove(&v->dq[0], &v->dq[1], sizeof v->dq[0] * (DMDT_QUEUE - 1));
        v->dqn--;
    }
    snprintf(v->dq[v->dqn].a1, sizeof v->dq[v->dqn].a1, "%s", a1);
    v->dq[v->dqn].a2 = a2;
    v->dq[v->dqn].a3 = a3;
    v->dq[v->dqn].n = n;
    v->dqn++;
    if (!dmdt_reap(v))
        tlog(WL_INFO, "video nvss: dmdt %s queued: the previous dmdt still runs", a1);
    dmdt_pump(v);
}

static int vn_open(video_sink *s, const video_format *f)
{
    vnvss *v = (vnvss *)s;
    uint8_t params[24];
    uint32_t u;
    int rc;
    if (v->opened)
        return VS_OK;
    if (load(v))
        return VS_ERR;
    if (!v->kd) {
        uint64_t t0 = ms_now();
        rc = v->kd_init();
        timed(v, T_INIT, "kdInitializeNV", t0);
        if (rc) {
            tlog(WL_ERROR, "video nvss: kdInitializeNV -> %d", rc);
            return VS_ERR;
        }
        v->kd = 1;
    }
    memset(params, 0, sizeof params);
    u = v->c.output_device ? 1u : 0u;
    memcpy(params, &u, 4);
    params[8] = 0x64;
    params[9] = 0x01;
    params[10] = (uint8_t)v->c.layer;
    u = 8;
    memcpy(params + 12, &u, 4);
    {
        uint64_t t0 = ms_now();
        rc = v->open(&v->h, params);
        timed(v, T_OPEN, "NvSSVideoOpen", t0);
    }
    if (rc) {
        tlog(WL_DEBUG, "video nvss: NvSSVideoOpen(layer %u) -> 0x%x", v->c.layer, (unsigned)rc);
        return VS_BUSY;
    }
    v->opened = 1;
    v->fmt = *f;
    {
        struct {
            uint32_t w, h;
            float fps;
        } sc;
        sc.w = f->width;
        sc.h = f->height;
        sc.fps = (float)(v->c.fps ? v->c.fps : f->fps ? f->fps : 30u);
        rc = v->configure(v->h, &sc);
    }
    if (!rc) {
        attr_prepare(v);
        rc = v->get_attr(v->h, v->attr);
        attr_check(v, "NvSSVideoGetAttribs");
    }
    if (!rc) {
        uint32_t r[8];
        r[0] = r[1] = 0;
        r[2] = f->width;
        r[3] = f->height;
        r[4] = v->c.x;
        r[5] = v->c.y;
        r[6] = v->c.w && v->c.h ? v->c.w : f->width;
        r[7] = v->c.w && v->c.h ? v->c.h : f->height;
        v->attr[8] = 1;
        memcpy(v->attr + 12, r, sizeof r);
        rc = v->set_attr(v->h, v->attr);
        attr_check(v, "NvSSVideoSetAttribs");
        tlog(WL_INFO, "video nvss: decoder open, stream %ux%u -> layer %u at %u,%u %ux%u, output %u", f->width, f->height,
                 v->c.layer, r[4], r[5], r[6], r[7], v->c.output_device);
    }
    if (rc) {
        tlog(WL_ERROR, "video nvss: configure / attributes -> 0x%x, decoder closed", (unsigned)rc);
        v->close(v->h);
        v->opened = 0;
        return VS_ERR;
    }
    return VS_OK;
}

static int vn_decode(video_sink *s, const uint8_t *p, size_t n, int config)
{
    vnvss *v = (vnvss *)s;
    nv_desc d;
    unsigned fps = v->c.fps ? v->c.fps : v->fmt.fps ? v->fmt.fps : 30u;
    int rc;
    uint64_t start;
    if (!v->opened)
        return -1;
    memset(&d, 0, sizeof d);
    d.p = p;
    d.len = (uint32_t)n;
    d.picture = config ? 0 : 1;
    start = ms_now();
    for (;;) {
        rc = v->decode(v->h, &d, 1000u / fps);
        if ((unsigned)rc != NV_RETRY)
            break;
        if (ms_now() - start >= NV_RETRY_BUDGET_MS)
            return config ? rc : VS_BACKLOG; /* still busy at the end of the budget: the picture was not taken */
        {
            struct timespec ts = {0, 10000000L};
            nanosleep(&ts, NULL);
        }
    }
    return rc;
}

static int vn_show(video_sink *s, int on)
{
    vnvss *v = (vnvss *)s;
    int rc;
    if (!v->opened)
        return -1;
    attr_prepare(v);
    rc = v->get_attr(v->h, v->attr);
    attr_check(v, "NvSSVideoGetAttribs");
    if (!rc) {
        v->attr[0x3d] = on ? 0 : 1;
        v->attr[0x3c] = 1;
        rc = v->set_attr(v->h, v->attr);
        attr_check(v, "NvSSVideoSetAttribs");
    }
    tlog(WL_INFO, "video nvss: layer %s -> 0x%x", on ? "shown" : "hidden", (unsigned)rc);
    if (on && v->c.dmdt && !v->switched) {
        dmdt(v, "dc", v->c.dmdt_ctx, v->c.layer, 3);
        dmdt(v, "sc", 0, v->c.dmdt_ctx, 3);
        v->switched = 1;
    }
    return rc;
}

static void vn_close(video_sink *s, const char *why)
{
    vnvss *v = (vnvss *)s;
    if (v->opened) {
        attr_prepare(v);
        if (!v->get_attr(v->h, v->attr)) {
            attr_check(v, "NvSSVideoGetAttribs");
            v->attr[0x3c] = 1;
            v->attr[0x3d] = 1;
            v->set_attr(v->h, v->attr);
            attr_check(v, "NvSSVideoSetAttribs");
        }
        {
            uint64_t t0 = ms_now();
            unsigned rc = (unsigned)v->close(v->h);
            timed(v, T_CLOSE, "NvSSVideoClose", t0);
            tlog(WL_INFO, "video nvss: decoder closed (%s) -> 0x%x", why ? why : "-", rc);
        }
        v->opened = 0;
        v->h = NULL;
    }
    if (v->switched) {
        dmdt(v, "sc", 0, v->c.dmdt_restore, 3);
        v->switched = 0;
    }
}

static void vn_release(video_sink *s)
{
    vnvss *v = (vnvss *)s;
    vn_close(s, "stream end");
    if (v->kd) {
        uint64_t t0 = ms_now();
        v->kd_term();
        timed(v, T_TERM, "kdTerminateNV", t0);
        v->kd = 0;
    }
}

static int vn_tick(video_sink *s)
{
    vnvss *v = (vnvss *)s;
    if (v->dqn)
        dmdt_pump(v);
    return v->dqn != 0;
}

static void vn_destroy(video_sink *s)
{
    vnvss *v = (vnvss *)s;
    uint64_t end;
    vn_release(s);
    end = ms_now() + DMDT_FLUSH_MS; /* the context restore must not be lost at exit: bounded */
    while (v->dqn && ms_now() < end) {
        struct timespec ts = {0, 10000000L};
        dmdt_pump(v);
        if (v->dqn)
            nanosleep(&ts, NULL);
    }
    if (v->dqn)
        tlog(WL_WARN, "video nvss: %u dmdt call(s) not run at exit (the previous dmdt did not end within %d ms)", v->dqn, DMDT_FLUSH_MS);
    if (v->lib_ss)
        dlclose(v->lib_ss);
    if (v->lib_kd)
        dlclose(v->lib_kd);
    free(v);
}

static const struct video_sink_ops VN_OPS = {"nvss", vn_open, vn_decode, vn_show, vn_close, vn_release, vn_destroy, vn_tick};

video_sink *video_nvss_create(const video_nvss_cfg *cfg, char *err, size_t errcap)
{
    vnvss *v = calloc(1, sizeof *v);
    if (!v) {
        snprintf(err, errcap, "video_nvss: out of memory");
        return NULL;
    }
    v->c = *cfg;
    v->base.ops = &VN_OPS;
    return &v->base;
}
