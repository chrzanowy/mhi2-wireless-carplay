/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Scheduling priorities (config keys prio_main, prio_video_thread, prio_cluster, prio_audio; airplayd.conf.example).
 * Factory values (MU1161 /eso/production/dio_manager.json, object "airplay"): SCREEN_RECEIVER_THREAD_PRIO=17,
 * AUDIO_RECEIVER_THREAD_PRIO=18, TIME_SYNC_CLIENT_THREAD_PRIO=19; the rest of the factory threads run at 10, the QNX default.
 * The poll() loop runs at prio_main (ap_loop_prio; media.c never asks for the video state any more: the main screen has its own
 * thread). Each media thread (mworker.h) sets its own priority with ap_prio_set_self at start; the libnvaudio threads are created
 * at theirs (audio/src/nvaudio.h, prio_audio_writer, prio_audio_reader; 0 there = prio_audio, media.c). Defaults (owner,
 * 2026-11-22): loop, video and cluster 13; audio, writer and reader 18.
 * QNX only (pthread_setschedparam, the policy kept); elsewhere every request is ignored and the start says so in one log line.
 * A failure is logged and never stops the daemon. */
#ifndef AP_PRIO_H
#define AP_PRIO_H

/* outcome of a request (the same values as NVA_PRIO_* of audio/src/nvaudio.h) */
enum { AP_PRIO_NONE = 0, AP_PRIO_SET = 1, AP_PRIO_FAILED = -1, AP_PRIO_IGNORED = 2 };

typedef struct {
    unsigned prio_main, prio_video;  /* 0 = leave unchanged */
    unsigned orig;                   /* the loop's priority at start (0 = unknown: not on QNX) */
    unsigned want;                   /* the priority last asked for (0 = none yet) */
    unsigned cur;                    /* the priority last set (0 = still orig) */
    int status, err;                 /* outcome of the last request (AP_PRIO_*), errno of a failure */
    unsigned changes, failures;
    /* sets the calling thread; NULL = ap_prio_set_self (tests put a recorder here) */
    int (*set)(void *ctx, unsigned prio, int *errnum);
    void *ctx;
} ap_loop_prio;

/* The calling thread's priority: AP_PRIO_SET, AP_PRIO_FAILED (errno in *errnum), AP_PRIO_IGNORED (not QNX), AP_PRIO_NONE (0). */
int ap_prio_set_self(unsigned prio, int *errnum);
/* The calling thread's priority now (0 when unknown: not QNX). */
unsigned ap_prio_get_self(void);
/* The priority the loop should run at: prio_video while a main-screen stream is connected, else prio_main; a 0 key falls back to
   the next one (prio_video 0 -> the main priority, prio_main 0 -> orig); 0 = nothing to set. */
unsigned ap_loop_prio_wanted(unsigned prio_main, unsigned prio_video, unsigned orig, int video_connected);
/* Fills lp and logs one line: on QNX the loop's priority at start, elsewhere "thread priorities ignored on this system (...)". */
void ap_loop_prio_init(ap_loop_prio *lp, unsigned prio_main, unsigned prio_video, unsigned prio_audio_writer,
                       unsigned prio_audio_reader);
/* Moves the loop to the wanted priority for this state when it differs from the last request (info line on a change, a warning
   with the errno text on a failure; a failed value is not tried again until the state changes). Returns AP_PRIO_*. */
int ap_loop_prio_sync(ap_loop_prio *lp, int video_connected, const char *why);
const char *ap_prio_text(int status);
#endif
