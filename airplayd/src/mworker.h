/* SPDX-License-Identifier: GPL-3.0-or-later */
/* One media thread (media.h): a FIFO of items from the main loop, an optional set of descriptors of its own, a timer, a liveness
 * stamp and a bounded stop.
 *
 *   main loop                         worker thread
 *   mw_push(kind, bytes / ptr)  --->  item(ctx, it)   in queue order, one at a time; the item is freed (and command bytes wiped)
 *   mw_room()  (data only)            tick(ctx) -> ms until the next tick (-1 = none); fds(ctx) / ready(ctx): its own sockets
 *                                     the tick runs after the queue was drained and also between two items once it is due
 *                                     (a long queue never starves the timers); fini(ctx) once on the thread before it ends
 *   mw_busy_ns()  <-- busy stamp      the stamp is set before every item / tick / ready call and cleared before it sleeps
 *   wake_main(ctx) <--                called by the worker when a queue that the main loop found full has room again
 *
 * Data items (MW_DATA) count against cap_bytes: mw_room() says 0 from the moment the queued bytes reach the cap until the worker
 * brought them below 3/4 of it (then wake_main). The main loop does not read the socket meanwhile, so TCP holds the phone back:
 * nothing is dropped. Commands (kind > 0) are always queued: their number is small by construction (one per stream event).
 * Everything in the struct below the config is protected by mx; the worker never holds mx across item(), tick(), poll() or
 * ready(). The thread blocks all signals (they stay with the main loop) and sets its own priority (prio.h) at start. Its stack
 * size is explicit (stack_kb, rounded up to 16 KB; QNX's default is small and differs between releases).
 * The wake-up is a pipe (non-blocking both ends) the worker polls next to its own descriptors. */
#ifndef AP_MWORKER_H
#define AP_MWORKER_H
#include <stddef.h> /* first: the QNX 6.5 headers need this order */
#include <poll.h>
#include <pthread.h>
#include <stdint.h>

#define MW_DATA 0
#define MW_MAX_FDS 8
#define MW_STACK_KB_DEFAULT 256

typedef struct mw_item {
    struct mw_item *next;
    int kind;          /* MW_DATA or a command of the owner (> 0) */
    unsigned arg;
    uint64_t t_ns;     /* when it was queued (monotonic) */
    void *ptr;         /* a command's object: owned by the worker from mw_push on (item() must take or free it) */
    size_t len;
    uint8_t data[];    /* len bytes */
} mw_item;

typedef struct {
    const char *name;
    unsigned prio;     /* 0 = unchanged */
    size_t cap_bytes;  /* data bytes the queue may hold (0 = no data items expected) */
    void (*item)(void *ctx, mw_item *it, uint64_t now_ns);
    int (*tick)(void *ctx, uint64_t now_ns);                 /* NULL = none; returns ms until it wants to run again, -1 = none */
    int (*fds)(void *ctx, struct pollfd *p, int max);        /* NULL = none; its own descriptors, returns how many */
    void (*ready)(void *ctx, struct pollfd *p, int n, uint64_t now_ns);
    void (*wake_main)(void *ctx);                            /* room again (called on the worker thread, no lock held) */
    void (*fini)(void *ctx);                                 /* NULL = none; on the thread after the last item, before it ends */
    void *ctx;
    unsigned stack_kb;                                       /* 0 = MW_STACK_KB_DEFAULT */
    /* tests: sets the thread's priority instead of ap_prio_set_self */
    int (*set_prio)(unsigned prio, int *errnum);
} mw_cfg;

typedef struct {
    mw_cfg c;
    pthread_t th;
    pthread_mutex_t mx;
    int wake[2];
    int started;              /* the thread runs (main loop only) */
    /* under mx */
    int stop, done;
    mw_item *head, *tail;
    size_t qbytes, qitems;
    size_t qbytes_max, qitems_max;  /* highest since the last mw_take_queue_max */
    uint64_t qwait_max_ns;          /* longest time an item waited, same period */
    int full;
    uint64_t busy_since_ns;   /* 0 = waiting */
    uint64_t rounds;
    int prio_status, prio_err; /* AP_PRIO_* of the start, its errno */
    int prio_known;
    int stack_err;            /* pthread_attr_setstacksize failed (main loop, at start): the system default is used */
} mworker;

/* 0 = the thread runs. The struct must stay where it is until mw_stop returned. */
int mw_start(mworker *w, const mw_cfg *cfg);
/* Queue an item (bytes copied, ptr handed over). 0 queued; -1 not running or out of memory (ptr is NOT taken then). */
int mw_push(mworker *w, int kind, unsigned arg, const void *p, size_t n, void *ptr);
/* 1 = data may be pushed now (main loop: poll the socket), 0 = full (wake_main comes when it drained). */
int mw_room(mworker *w);
/* Drops the queued data items (a stream ended: no point decoding what is left); commands stay. Returns the bytes dropped. */
size_t mw_drop_data(mworker *w);
/* ns the worker is in its current step (0 = waiting). */
uint64_t mw_busy_ns(mworker *w, uint64_t now_ns);
/* The start stamp of the current step (0 = waiting): a different value later means that step ended. */
uint64_t mw_busy_stamp(mworker *w);
/* Items queued now (data and commands). */
size_t mw_queued(mworker *w);
/* Queue numbers since the last call (then reset to the current values). */
void mw_take_queue_max(mworker *w, size_t *bytes_now, size_t *bytes_max, size_t *items_max, uint64_t *wait_max_ns);
/* Stops after the queued items: 0 joined, 1 was not running, -1 still busy after wait_ms (detached: the worker and what it
   uses must then stay allocated; the daemon is about to exit). */
int mw_stop(mworker *w, unsigned wait_ms);
/* The same in three steps, so several workers stop in parallel under one deadline: mw_stop_begin (stop asked, woken), mw_ended
   (1 = its thread returned), mw_stop_end (joined: 0; still running: detached, -1; not running: 1). */
void mw_stop_begin(mworker *w);
int mw_ended(mworker *w);
int mw_stop_end(mworker *w);
void mw_lock(mworker *w);
void mw_unlock(mworker *w);
/* The start's priority outcome (AP_PRIO_*, errno); 0 / not known until the thread ran. */
int mw_prio(mworker *w, int *err);
#endif
