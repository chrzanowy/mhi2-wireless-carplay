/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Main loop priority, see prio.h. */
#include "prio.h"

#include <pthread.h>
#include <string.h>
#ifdef __QNX__
#include <sched.h>
#endif

#include "wlcp_log.h"

int ap_prio_set_self(unsigned prio, int *errnum)
{
    if (errnum)
        *errnum = 0;
    if (!prio)
        return AP_PRIO_NONE;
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
            return AP_PRIO_FAILED;
        }
        return AP_PRIO_SET;
    }
#else
    return AP_PRIO_IGNORED;
#endif
}

unsigned ap_prio_get_self(void)
{
#ifdef __QNX__
    struct sched_param sp;
    int policy;
    if (pthread_getschedparam(pthread_self(), &policy, &sp) == 0 && sp.sched_priority > 0)
        return (unsigned)sp.sched_priority;
#endif
    return 0;
}

unsigned ap_loop_prio_wanted(unsigned prio_main, unsigned prio_video, unsigned orig, int video_connected)
{
    unsigned base = prio_main ? prio_main : orig;
    if (video_connected && prio_video)
        return prio_video;
    return base;
}

const char *ap_prio_text(int status)
{
    return status == AP_PRIO_SET ? "set" : status == AP_PRIO_FAILED ? "failed" : status == AP_PRIO_IGNORED ? "ignored on this system"
                                                                                                     : "not asked";
}

void ap_loop_prio_init(ap_loop_prio *lp, unsigned prio_main, unsigned prio_video, unsigned prio_audio_writer,
                       unsigned prio_audio_reader)
{
    memset(lp, 0, sizeof *lp);
    lp->prio_main = prio_main;
    lp->prio_video = prio_video;
    lp->orig = ap_prio_get_self();
#ifdef __QNX__
    wlcp_log(WL_INFO, "thread priorities: loop at %u now (prio_main %u, prio_video %u), audio writer %u, microphone reader %u (0 = "
             "unchanged)", lp->orig, prio_main, prio_video, prio_audio_writer, prio_audio_reader);
#else
    wlcp_log(WL_INFO, "thread priorities ignored on this system (prio_main %u, prio_video %u, prio_audio_writer %u, "
             "prio_audio_reader %u)", prio_main, prio_video, prio_audio_writer, prio_audio_reader);
#endif
}

int ap_loop_prio_sync(ap_loop_prio *lp, int video_connected, const char *why)
{
    unsigned want = ap_loop_prio_wanted(lp->prio_main, lp->prio_video, lp->orig, video_connected);
    unsigned from = lp->cur ? lp->cur : lp->want ? lp->want : lp->orig;
    int r, e = 0;
    if (!want || want == lp->want)
        return AP_PRIO_NONE;
    lp->want = want;
    if (want == lp->cur) /* back to where it is (an earlier request failed) */
        return AP_PRIO_NONE;
    r = lp->set ? lp->set(lp->ctx, want, &e) : ap_prio_set_self(want, &e);
    lp->status = r;
    lp->err = e;
    if (r == AP_PRIO_SET) {
        lp->changes++;
        lp->cur = want;
        wlcp_log(WL_INFO, "loop priority %u -> %u (%s)", from, want, why ? why : "-");
    } else if (r == AP_PRIO_FAILED) {
        lp->failures++;
        wlcp_log(WL_WARN, "loop priority %u not set (%s): %s", want, why ? why : "-", strerror(e));
    }
    return r;
}
