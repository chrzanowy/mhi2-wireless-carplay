/* SPDX-License-Identifier: GPL-3.0-or-later
 * Time for the C parts of this repository: one monotonic clock, one deadline type, one safe difference.
 *
 * Why: `now - since` in unsigned arithmetic wraps to a huge number when `since` was read from the clock after `now` (another
 * thread, or a fresh read inside a loop round that works with one older `now`), and a timer then fires at once (car 2026-12-21,
 * issue #11: every audio duck undone after 0-1 ms). So timers are not differences here:
 *   "something is to happen at T"   -> wl_deadline: set once, then only compared with the clock
 *   "how long ago was that"         -> wl_elapsed_ms / wl_elapsed_ns: 0 when the stamp is newer than now
 *
 * Rules:
 *  - Time is 64 bit. Never widen a wrapped 32-bit millisecond clock to use it here: read the clock with wl_mono_ms.
 *  - wl_deadline is in milliseconds only; the unit of everything else is in its name (_ms, _ns).
 *  - Nothing here locks. A deadline that several threads use belongs under the lock of its owner.
 *  - A module gets the time as an argument (now_ms) where its caller has it, else a wl_clock it calls; tests pass their own.
 *
 * Header only: a preloaded library (bthook) must not import anything new, and no build needs another source file. */
#ifndef WL_CLOCK_H
#define WL_CLOCK_H

/* no <limits.h>: with the QNX 6.5 sysroot a <stddef.h> after it does not define size_t (airplayd/build.sh) */
#include <stddef.h>
#include <stdint.h>
#include <time.h>

/* ---- the clock ---- */

/* CLOCK_MONOTONIC: counts from boot on QNX, never set back */
static inline uint64_t wl_mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static inline uint64_t wl_mono_ms(void) { return wl_mono_ns() / 1000000u; }

/* a clock that is passed in: the monotonic one, or a test's */
typedef struct {
    uint64_t (*now_ms)(void *ctx);
    void *ctx;
} wl_clock;

static inline uint64_t wl_clock_now_ms(const wl_clock *c) { return c->now_ms(c->ctx); }

static inline uint64_t wl_clock_mono_fn(void *ctx)
{
    (void)ctx;
    return wl_mono_ms();
}

static inline wl_clock wl_clock_mono(void)
{
    wl_clock c;
    c.now_ms = wl_clock_mono_fn;
    c.ctx = 0;
    return c;
}

/* ---- a deadline ---- */

/* All zero = unarmed: neither due nor waiting. */
typedef struct {
    uint64_t at_ms;
    uint8_t armed;
} wl_deadline;

/* after_ms from now_ms (again: moves it) */
static inline void wl_deadline_set(wl_deadline *d, uint64_t now_ms, uint32_t after_ms)
{
    d->at_ms = now_ms > UINT64_MAX - after_ms ? UINT64_MAX : now_ms + after_ms;
    d->armed = 1;
}

static inline void wl_deadline_clear(wl_deadline *d)
{
    d->at_ms = 0;
    d->armed = 0;
}

/* armed and reached (it stays armed: the owner clears it or sets it again) */
static inline int wl_deadline_due(const wl_deadline *d, uint64_t now_ms) { return d->armed && now_ms >= d->at_ms; }

/* armed and still ahead. "Not before T, and at once when there is no T" is !wl_deadline_waiting() */
static inline int wl_deadline_waiting(const wl_deadline *d, uint64_t now_ms) { return d->armed && now_ms < d->at_ms; }

/* for poll / select: -1 unarmed, 0 due, else the milliseconds left (at most WL_LEFT_MAX_MS, what an int holds) */
#define WL_LEFT_MAX_MS 0x7fffffff
static inline int wl_deadline_left_ms(const wl_deadline *d, uint64_t now_ms)
{
    uint64_t left;
    if (!d->armed)
        return -1;
    if (now_ms >= d->at_ms)
        return 0;
    left = d->at_ms - now_ms;
    return left > WL_LEFT_MAX_MS ? WL_LEFT_MAX_MS : (int)left;
}

/* the shorter of two waits as wl_deadline_left_ms returns them (negative = none) */
static inline int wl_sooner_ms(int a, int b) { return a < 0 ? b : b < 0 || a < b ? a : b; }

/* ---- time since ---- */

static inline uint64_t wl_elapsed_ms(uint64_t now_ms, uint64_t since_ms) { return now_ms > since_ms ? now_ms - since_ms : 0; }
static inline uint64_t wl_elapsed_ns(uint64_t now_ns, uint64_t since_ns) { return now_ns > since_ns ? now_ns - since_ns : 0; }

#endif
