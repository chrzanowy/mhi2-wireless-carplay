/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Logging from any thread, see tlog.h. */
#include "tlog.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "wlcp_log.h"

static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_main;
static int g_main_set;
static struct {
    int level;
    char text[TLOG_LINE];
} g_q[TLOG_QUEUE];
static unsigned g_head, g_n, g_lost;
static unsigned long g_lost_total;
static void (*g_wake)(void *);
static void *g_wake_ctx;
static int g_draining; /* main thread only: tlog_drain is writing (a wlcp_log inside it must not drain again) */

void tlog_init(void)
{
    pthread_mutex_lock(&g_mx);
    g_main = pthread_self();
    g_main_set = 1;
    pthread_mutex_unlock(&g_mx);
}

void tlog_set_wake(void (*wake)(void *ctx), void *ctx)
{
    pthread_mutex_lock(&g_mx);
    g_wake = wake;
    g_wake_ctx = ctx;
    pthread_mutex_unlock(&g_mx);
}

int tlog_on_main(void)
{
    int r;
    pthread_mutex_lock(&g_mx);
    r = !g_main_set || pthread_equal(g_main, pthread_self());
    pthread_mutex_unlock(&g_mx);
    return r;
}

void tlog(int level, const char *fmt, ...)
{
    va_list ap;
    char line[TLOG_LINE];
    if (tlog_on_main()) {
        tlog_drain(); /* the queued lines first: they happened earlier */
        va_start(ap, fmt);
        vsnprintf(line, sizeof line, fmt, ap);
        va_end(ap);
        wlcp_log(level, "%s", line);
        return;
    }
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_mx);
    if (g_n < TLOG_QUEUE) {
        unsigned i = (g_head + g_n) % TLOG_QUEUE;
        g_q[i].level = level;
        memcpy(g_q[i].text, line, sizeof line);
        if (!g_n++ && g_wake) /* under the lock: after tlog_set_wake(NULL) no thread calls the old hook any more */
            g_wake(g_wake_ctx);
    } else {
        g_lost++;
        g_lost_total++;
    }
    pthread_mutex_unlock(&g_mx);
}

static void drain(void)
{
    for (;;) {
        int level = 0, have = 0;
        unsigned lost = 0;
        char line[TLOG_LINE];
        pthread_mutex_lock(&g_mx);
        if (g_n) {
            level = g_q[g_head].level;
            memcpy(line, g_q[g_head].text, sizeof line);
            g_head = (g_head + 1) % TLOG_QUEUE;
            g_n--;
            have = 1;
        } else {
            lost = g_lost;
            g_lost = 0;
        }
        pthread_mutex_unlock(&g_mx);
        if (have) {
            wlcp_log(level, "%s", line);
            continue;
        }
        if (lost)
            wlcp_log(WL_WARN, "log: %u line(s) of the media threads lost (queue of %d full)", lost, TLOG_QUEUE);
        return;
    }
}

void tlog_drain(void)
{
    int was = g_draining;
    g_draining = 1;
    drain();
    g_draining = was;
}

void tlog_before_log(void)
{
    if (!g_draining && tlog_on_main())
        tlog_drain();
}

unsigned tlog_pending(void)
{
    unsigned n;
    pthread_mutex_lock(&g_mx);
    n = g_n;
    pthread_mutex_unlock(&g_mx);
    return n;
}

unsigned long tlog_lost_total(void)
{
    unsigned long n;
    pthread_mutex_lock(&g_mx);
    n = g_lost_total;
    pthread_mutex_unlock(&g_mx);
    return n;
}
