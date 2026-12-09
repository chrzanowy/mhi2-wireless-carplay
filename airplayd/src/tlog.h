/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Logging from any thread. wlcp_log (wlcpd/wlcp_log.c) is not thread safe: only the main loop may call it. tlog() called on the
 * main thread (the one that called tlog_init) goes straight to wlcp_log; called on any other thread (the media threads, media.h)
 * the formatted line goes into a bounded queue (TLOG_QUEUE lines of TLOG_LINE bytes; lines beyond are counted and reported as one
 * line) and the main loop writes it at its next tlog_drain(). The first queued line after an empty queue calls the wake hook (under
 * the queue's mutex: once tlog_set_wake(NULL) returned, no thread calls the old hook), so the main loop does not sleep on a queued
 * line. The hook must not block (media.c: one byte into a non-blocking pipe). tlog_before_log() is installed as wlcp_log's
 * "before" hook (wlcp_log_set_before): every line the main loop writes with wlcp_log first writes the queued thread lines, so the
 * log stays in order.
 * The same rule as everywhere: no keys, seeds, identifiers or phone names in a line. */
#ifndef AP_TLOG_H
#define AP_TLOG_H

#define TLOG_QUEUE 64
#define TLOG_LINE 512

/* Marks the calling thread as the main thread (the one that may call wlcp_log). */
void tlog_init(void);
/* Called (from the logging thread, with the queue lock held) when a line was queued into an empty queue; NULL = none. */
void tlog_set_wake(void (*wake)(void *ctx), void *ctx);
void tlog(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
/* Main thread: write the queued lines (in order) with wlcp_log. */
void tlog_drain(void);
/* wlcp_log's before hook: tlog_drain on the main thread, nothing elsewhere or while a drain is writing. */
void tlog_before_log(void);
/* 1 on the main thread (or before tlog_init). */
int tlog_on_main(void);
/* tests: lines queued and not drained yet, lines lost to a full queue since the start */
unsigned tlog_pending(void);
unsigned long tlog_lost_total(void);
#endif
