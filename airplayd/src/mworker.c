/* SPDX-License-Identifier: GPL-3.0-or-later */
/* One media thread, see mworker.h. */
#include "mworker.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ap_net.h"
#include "prio.h"
#include "wl_clock.h"

void mw_lock(mworker *w) { pthread_mutex_lock(&w->mx); }
void mw_unlock(mworker *w) { pthread_mutex_unlock(&w->mx); }

static void wake(mworker *w)
{
    char b = 1;
    if (w->wake[1] >= 0 && write(w->wake[1], &b, 1) < 0) {
        /* full pipe (EAGAIN): a wake-up is pending anyway */
    }
}

static void free_item(mw_item *it)
{
    if (it->kind != MW_DATA && it->len) /* commands may carry a stream key */
        memset(it->data, 0, it->len);
    free(it);
}

static void set_busy(mworker *w, uint64_t now)
{
    mw_lock(w);
    w->busy_since_ns = now ? now : 1;
    mw_unlock(w);
}

/* the owner's tick; returns when it wants to run again (0 = no timer) */
static uint64_t run_tick(mworker *w, uint64_t now)
{
    int t;
    if (!w->c.tick)
        return 0;
    set_busy(w, now);
    t = w->c.tick(w->c.ctx, now);
    return t < 0 ? 0 : now + (uint64_t)t * 1000000ull;
}

static void *mw_main(void *arg)
{
    mworker *w = arg;
    sigset_t all;
    int e = 0, st;
    uint64_t next_tick = 0; /* 0 = the tick has no timer now */
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL); /* signals stay with the main loop */
    st = w->c.set_prio ? w->c.set_prio(w->c.prio, &e) : ap_prio_set_self(w->c.prio, &e);
    mw_lock(w);
    w->prio_status = st;
    w->prio_err = e;
    w->prio_known = 1;
    mw_unlock(w);
    next_tick = w->c.tick ? ap_now_ns() | 1u : 0; /* due at once: a queue that is never empty still gets its ticks */
    for (;;) {
        struct pollfd p[1 + MW_MAX_FDS];
        int n = 1, t, stop = 0;
        uint64_t now;
        for (;;) { /* every queued item first, in order; a due tick runs between two of them */
            mw_item *it;
            int room = 0;
            now = ap_now_ns();
            if (next_tick && now >= next_tick)
                next_tick = run_tick(w, now);
            mw_lock(w);
            it = w->head;
            if (it) {
                w->head = it->next;
                if (!w->head)
                    w->tail = NULL;
                w->qitems--;
                if (it->kind == MW_DATA)
                    w->qbytes -= it->len;
                if (wl_elapsed_ns(now, it->t_ns) > w->qwait_max_ns)
                    w->qwait_max_ns = wl_elapsed_ns(now, it->t_ns);
                if (w->full && w->qbytes < w->c.cap_bytes / 4 * 3) {
                    w->full = 0;
                    room = 1;
                }
                w->busy_since_ns = now ? now : 1;
            } else
                stop = w->stop;
            mw_unlock(w);
            if (!it)
                break;
            if (room && w->c.wake_main)
                w->c.wake_main(w->c.ctx);
            w->c.item(w->c.ctx, it, now);
            free_item(it);
        }
        if (stop)
            break;
        now = ap_now_ns();
        next_tick = run_tick(w, now);
        set_busy(w, now);
        p[0].fd = w->wake[0];
        p[0].events = POLLIN;
        p[0].revents = 0;
        if (w->c.fds) {
            int k = w->c.fds(w->c.ctx, p + 1, MW_MAX_FDS), i;
            for (i = 0; i < k; i++)
                p[1 + i].revents = 0;
            n += k;
        }
        mw_lock(w);
        w->busy_since_ns = 0;
        w->rounds++;
        mw_unlock(w);
        /* a timer of the owner, else a slow round anyway (nothing to do: no cost) */
        now = ap_now_ns();
        t = !next_tick ? 1000 : next_tick <= now ? 0 : (next_tick - now) / 1000000u >= 1000 ? 1000 : (int)((next_tick - now + 999999u) / 1000000u);
        if (poll(p, (nfds_t)n, t) < 0 && errno != EINTR) {
            struct timespec ts = {0, 10000000L}; /* poll itself failed: never spin */
            nanosleep(&ts, NULL);
        }
        if (p[0].revents) {
            char b[64];
            while (read(w->wake[0], b, sizeof b) > 0)
                ;
        }
        if (n > 1 && w->c.ready) {
            now = ap_now_ns();
            set_busy(w, now);
            w->c.ready(w->c.ctx, p + 1, n - 1, now);
        }
    }
    if (w->c.fini) {
        set_busy(w, ap_now_ns());
        w->c.fini(w->c.ctx);
    }
    mw_lock(w);
    w->done = 1;
    w->busy_since_ns = 0;
    mw_unlock(w);
    return NULL;
}

int mw_start(mworker *w, const mw_cfg *cfg)
{
    pthread_attr_t a;
    int r;
    memset(w, 0, sizeof *w);
    w->c = *cfg;
    w->wake[0] = w->wake[1] = -1;
    if (pthread_mutex_init(&w->mx, NULL))
        return -1;
    if (pipe(w->wake)) {
        w->wake[0] = w->wake[1] = -1;
        pthread_mutex_destroy(&w->mx);
        return -1;
    }
    net_nonblock(w->wake[0]);
    net_nonblock(w->wake[1]);
    fcntl(w->wake[0], F_SETFD, FD_CLOEXEC);
    fcntl(w->wake[1], F_SETFD, FD_CLOEXEC);
    if (pthread_attr_init(&a)) {
        r = -1;
    } else {
        size_t kb = w->c.stack_kb ? w->c.stack_kb : MW_STACK_KB_DEFAULT, sz;
        kb = (kb + 15u) / 16u * 16u; /* a multiple of every page size in use (4 KB, 16 KB) */
        sz = kb * 1024u;
#ifdef PTHREAD_STACK_MIN
        if (sz < (size_t)PTHREAD_STACK_MIN) /* Linux on arm64: 128 KB */
            sz = ((size_t)PTHREAD_STACK_MIN + 16383u) / 16384u * 16384u;
#endif
        if (pthread_attr_setstacksize(&a, sz))
            w->stack_err = 1;
        w->started = 1; /* before the thread runs: it reads it too (mw_queued) */
        r = pthread_create(&w->th, &a, mw_main, w);
        pthread_attr_destroy(&a);
    }
    if (r) {
        w->started = 0;
        close(w->wake[0]);
        close(w->wake[1]);
        w->wake[0] = w->wake[1] = -1;
        pthread_mutex_destroy(&w->mx);
        return -1;
    }
    return 0;
}

int mw_push(mworker *w, int kind, unsigned arg, const void *p, size_t n, void *ptr)
{
    mw_item *it;
    int was_empty;
    if (!w->started)
        return -1;
    it = malloc(sizeof *it + n);
    if (!it)
        return -1;
    it->next = NULL;
    it->kind = kind;
    it->arg = arg;
    it->t_ns = ap_now_ns();
    it->ptr = ptr;
    it->len = n;
    if (n)
        memcpy(it->data, p, n);
    mw_lock(w);
    was_empty = !w->head;
    if (w->tail)
        w->tail->next = it;
    else
        w->head = it;
    w->tail = it;
    w->qitems++;
    if (kind == MW_DATA)
        w->qbytes += n;
    if (w->qbytes > w->qbytes_max)
        w->qbytes_max = w->qbytes;
    if (w->qitems > w->qitems_max)
        w->qitems_max = w->qitems;
    mw_unlock(w);
    if (was_empty)
        wake(w);
    return 0;
}

int mw_room(mworker *w)
{
    int r;
    if (!w->started)
        return 1;
    mw_lock(w);
    if (!w->full && w->qbytes >= w->c.cap_bytes)
        w->full = 1;
    r = !w->full;
    mw_unlock(w);
    return r;
}

size_t mw_drop_data(mworker *w)
{
    mw_item **pp, *dead = NULL;
    size_t bytes = 0;
    int room = 0;
    if (!w->started)
        return 0;
    mw_lock(w);
    w->tail = NULL;
    for (pp = &w->head; *pp;) {
        mw_item *it = *pp;
        if (it->kind == MW_DATA) {
            *pp = it->next;
            w->qitems--;
            w->qbytes -= it->len;
            bytes += it->len;
            it->next = dead;
            dead = it;
            continue;
        }
        w->tail = it;
        pp = &it->next;
    }
    if (w->full && w->qbytes < w->c.cap_bytes / 4 * 3) {
        w->full = 0;
        room = 1;
    }
    mw_unlock(w);
    while (dead) {
        mw_item *n = dead->next;
        free_item(dead);
        dead = n;
    }
    if (room && w->c.wake_main) /* on the main thread: the caller polls again anyway */
        w->c.wake_main(w->c.ctx);
    return bytes;
}

/* mw_ended without the started check (mw_stop_end cleared it) */
static int mw_ended_locked_check(mworker *w)
{
    int d;
    mw_lock(w);
    d = w->done;
    mw_unlock(w);
    return d;
}

uint64_t mw_busy_stamp(mworker *w)
{
    uint64_t b;
    if (!w->started)
        return 0;
    mw_lock(w);
    b = w->busy_since_ns;
    mw_unlock(w);
    return b;
}

size_t mw_queued(mworker *w)
{
    size_t n;
    if (!w->started)
        return 0;
    mw_lock(w);
    n = w->qitems;
    mw_unlock(w);
    return n;
}

uint64_t mw_busy_ns(mworker *w, uint64_t now_ns)
{
    uint64_t b;
    if (!w->started)
        return 0;
    mw_lock(w);
    b = w->busy_since_ns;
    mw_unlock(w);
    return b ? wl_elapsed_ns(now_ns, b) : 0;
}

void mw_take_queue_max(mworker *w, size_t *bytes_now, size_t *bytes_max, size_t *items_max, uint64_t *wait_max_ns)
{
    if (!w->started) {
        *bytes_now = *bytes_max = *items_max = 0;
        *wait_max_ns = 0;
        return;
    }
    mw_lock(w);
    *bytes_now = w->qbytes;
    *bytes_max = w->qbytes_max;
    *items_max = w->qitems_max;
    *wait_max_ns = w->qwait_max_ns;
    w->qbytes_max = w->qbytes;
    w->qitems_max = w->qitems;
    w->qwait_max_ns = 0;
    mw_unlock(w);
}

int mw_prio(mworker *w, int *err)
{
    int s;
    if (!w->started)
        return 0;
    mw_lock(w);
    s = w->prio_known ? w->prio_status : 0;
    if (err)
        *err = w->prio_err;
    mw_unlock(w);
    return s;
}

void mw_stop_begin(mworker *w)
{
    if (!w->started)
        return;
    mw_lock(w);
    w->stop = 1;
    mw_unlock(w);
    wake(w);
}

int mw_ended(mworker *w)
{
    int d;
    if (!w->started)
        return 1;
    mw_lock(w);
    d = w->done;
    mw_unlock(w);
    return d;
}

int mw_stop_end(mworker *w)
{
    if (!w->started)
        return 1;
    w->started = 0;
    if (!mw_ended_locked_check(w)) {
        pthread_detach(w->th); /* it may still use what it owns: the caller keeps that allocated */
        return -1;
    }
    pthread_join(w->th, NULL);
    while (w->head) { /* none normally: the worker drains the queue before it stops */
        mw_item *it = w->head;
        w->head = it->next;
        free(it->ptr);
        free_item(it);
    }
    w->tail = NULL;
    close(w->wake[0]);
    close(w->wake[1]);
    w->wake[0] = w->wake[1] = -1;
    pthread_mutex_destroy(&w->mx);
    return 0;
}

int mw_stop(mworker *w, unsigned wait_ms)
{
    uint64_t end;
    if (!w->started)
        return 1;
    mw_stop_begin(w);
    end = ap_now_ns() + (uint64_t)wait_ms * 1000000ull;
    while (!mw_ended(w) && ap_now_ns() < end) {
        struct timespec ts = {0, 2000000L};
        nanosleep(&ts, NULL);
    }
    return mw_stop_end(w);
}
