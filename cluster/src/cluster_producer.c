/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Glue between the alt-screen receive side and the producer library of the MOST bridge contract. See cluster_producer.h. */
#include "cluster_producer.h"
#include "cluster_rx.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* cluster_rx refuses an avcC the producer could not cache: both limits must stay the same */
typedef char cluster_cfg_max_matches[(CLUSTER_RX_CFG_MAX == PMCP_CFG_CACHE_MAX) ? 1 : -1];

static void lg(cluster_producer *cp, int level, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void lg(cluster_producer *cp, int level, const char *fmt, ...)
{
    char m[240];
    va_list ap;
    if (!cp->cfg.log) return;
    va_start(ap, fmt);
    vsnprintf(m, sizeof m, fmt, ap);
    va_end(ap);
    cp->cfg.log(cp->cfg.ctx, level, m);
}

/* at most CLUSTER_CFG_HEX_BYTES of the avcC as hex, one line */
static void log_hex(cluster_producer *cp, const char *what, const uint8_t *b, size_t n)
{
    char h[2 * CLUSTER_CFG_HEX_BYTES + 1];
    size_t i, m = n < CLUSTER_CFG_HEX_BYTES ? n : CLUSTER_CFG_HEX_BYTES;
    static const char X[] = "0123456789abcdef";
    for (i = 0; i < m; i++) {
        h[2 * i] = X[b[i] >> 4];
        h[2 * i + 1] = X[b[i] & 15];
    }
    h[2 * m] = 0;
    lg(cp, CP_LOG_INFO, "%s (%lu bytes): %s%s", what, (unsigned long)n, h, m < n ? "..." : "");
}

static uint64_t now_ms(cluster_producer *cp)
{
    return cp->cfg.now_ms ? cp->cfg.now_ms(cp->cfg.ctx) : pmcp_now_ms();
}

static void copy_path(char *dst, size_t cap, const char *v)
{
    snprintf(dst, cap, "%s", v);
}

const char *cluster_producer_state_name(int s)
{
    return s == CPS_ACTIVE ? "active" : s == CPS_BUSY ? "busy" : s == CPS_PREEMPTED ? "preempted" : s == CPS_RELEASED ? "released"
         : "idle";
}

void cluster_producer_init(cluster_producer *cp, const cluster_producer_cfg *cfg)
{
    memset(cp, 0, sizeof *cp);
    cp->cfg = *cfg;
    if (!cp->cfg.keyframe_min_ms) cp->cfg.keyframe_min_ms = 1000;
    if (!cp->cfg.owner_idle_ms) cp->cfg.owner_idle_ms = CLUSTER_OWNER_IDLE_MS;
    copy_path(cp->src_dir, sizeof cp->src_dir, cfg->src_dir ? cfg->src_dir : pmcp_most_src_dir());
    copy_path(cp->ring_path, sizeof cp->ring_path, cfg->ring_path ? cfg->ring_path : pmcp_most_ring_path());
    copy_path(cp->idr_path, sizeof cp->idr_path, cfg->idr_path ? cfg->idr_path : pmcp_most_idr_path());
    cp->lib.map.fd = -1;
    cp->state = CPS_IDLE;
}

void cluster_producer_new_stream(cluster_producer *cp)
{
    cp->have_cfg = 0;
    cp->cfg_len = 0;
    cp->logged_no_cfg = 0;
    cp->cfg_hex_logged = 0;
    cp->wait_key = 1;
    cp->wait_requested = 0;
    cp->kf_pending = 0;
    cp->since_key = 0;
}

static void fire_pending(cluster_producer *cp)
{
    uint64_t now;
    if (!cp->kf_pending) return;
    if (cp->state != CPS_ACTIVE) { cp->kf_pending = 0; return; }
    now = now_ms(cp);
    if (cp->kf_ever && now - cp->kf_last_ms < cp->cfg.keyframe_min_ms) return;   /* kept; fires when the window ends */
    cp->kf_pending = 0;
    cp->kf_ever = 1;
    cp->kf_last_ms = now;
    cp->st.kf_requests++;
    /* periodic requests come several times a second: not logged at all (visit 4: at info they filled airplayd.log in 10
       minutes; car test 2026-12-13: at debug, with the unit's log_level 3, they still pushed the session start out of the
       log within 5 minutes). Their number is in the statistics line (kfreq). Every other reason stays visible. */
    if (strcmp(cp->kf_why, "periodic")) lg(cp, CP_LOG_INFO, "keyframe request (%s)", cp->kf_why);
    if (cp->cfg.want_keyframe) cp->cfg.want_keyframe(cp->cfg.ctx, cp->kf_why);
}

static void request_kf(cluster_producer *cp, const char *why)
{
    if (!cp->kf_pending) snprintf(cp->kf_why, sizeof cp->kf_why, "%s", why);
    cp->kf_pending = 1;
    fire_pending(cp);
}

static void begin_wait(cluster_producer *cp, const char *why, int request_now)
{
    cp->wait_key = 1;
    cp->wait_requested = 0;
    if (request_now) { request_kf(cp, why); cp->wait_requested = 1; }
}

static void on_preempted(cluster_producer *cp)
{
    pmcp_owner o;
    cp->state = CPS_PREEMPTED;
    cp->st.preemptions++;
    cp->kf_pending = 0;
    if (pmcp_owner_read(cp->src_dir, &o) == PMCP_OK)
        lg(cp, CP_LOG_WARN, "preempted: owner now src=%s gen=%lu (ours was gen=%lu); writing stopped, session stop written",
           o.src, (unsigned long)o.gen, (unsigned long)cp->lib.owner.gen);
    else
        lg(cp, CP_LOG_WARN, "preempted: owner file gone (ours was gen=%lu); writing stopped, session stop written",
           (unsigned long)cp->lib.owner.gen);
    /* the library already wrote session stop (reason=preempted) and dropped ownership: this only unmaps */
    pmcp_producer_close(&cp->lib, NULL);
    cp->lib_open = 0;
}

static void gen_change(cluster_producer *cp, uint32_t g)
{
    lg(cp, CP_LOG_INFO, "ring generation %lu -> %lu: avcC again before the next keyframe, waiting for it",
       (unsigned long)cp->gen_seen, (unsigned long)g);
    cp->gen_seen = g;
    cp->st.gen_changes++;
    begin_wait(cp, "ring-generation", 1);
}

static void check_gen(cluster_producer *cp)
{
    uint32_t g = cp->lib.map.ring->generation;
    if (g != cp->gen_seen) gen_change(cp, g);
}

/* request: ask for a keyframe at once when a cached config is published (the phone was already streaming) */
static int do_start(cluster_producer *cp, const char *why, int request)
{
    int r;
    if (cp->state == CPS_ACTIVE) return CP_OK;
    cp->last_frame_ms = now_ms(cp);           /* a start attempt counts as activity: no idle release right after it */
    if (cp->lib_open) { pmcp_producer_close(&cp->lib, NULL); cp->lib_open = 0; }
    r = pmcp_producer_init(&cp->lib, PMCP_SRC_WIRELESS, cp->src_dir, cp->ring_path, cp->cfg.create_ring);
    if (r != PMCP_OK) {
        cp->state = CPS_BUSY;
        if (r == PMCP_E_NOENT || r == PMCP_E_PARSE) return CP_E_NORING;
        return CP_E_IO;
    }
    cp->lib_open = 1;
    r = pmcp_producer_acquire(&cp->lib);
    if (r != PMCP_OK) {
        pmcp_producer_close(&cp->lib, NULL);   /* not owned, no session: unmap only */
        cp->lib_open = 0;
        cp->state = CPS_BUSY;
        return r == PMCP_E_BUSY ? CP_E_BUSY : CP_E_IO;
    }
    r = pmcp_producer_session_start(&cp->lib);
    if (r != PMCP_OK) {
        pmcp_producer_close(&cp->lib, "error");
        cp->lib_open = 0;
        cp->state = CPS_BUSY;
        return r == PMCP_E_PREEMPTED ? CP_E_BUSY : CP_E_IO;
    }
    cp->state = CPS_ACTIVE;
    cp->st.starts++;
    cp->gen_seen = cp->lib.map.ring->generation;
    lg(cp, CP_LOG_INFO, "owner taken (src=wireless gen=%lu kind=in), session start, ring generation %lu",
       (unsigned long)cp->lib.owner.gen, (unsigned long)cp->gen_seen);
    if (cp->have_cfg) {
        /* the phone was already streaming: config first, then the next IDR */
        r = pmcp_producer_write_config(&cp->lib, cp->cfg_cache, cp->cfg_len);
        if (r == PMCP_E_PREEMPTED) { on_preempted(cp); return CP_E_BUSY; }
        if (r == PMCP_OK) cp->st.configs_out++;
        begin_wait(cp, why, request);
    } else {
        begin_wait(cp, why, 0);   /* a new stream starts with config + IDR; request only if a P frame comes first */
    }
    return CP_OK;
}

int cluster_producer_start(cluster_producer *cp)
{
    return do_start(cp, "start", 1);
}

static void release_idle(cluster_producer *cp, uint64_t idle_ms)
{
    lg(cp, CP_LOG_INFO, "no frame for %lu ms: session stop (idle), owner released; retaken at the next frame",
       (unsigned long)idle_ms);
    pmcp_producer_close(&cp->lib, "idle");   /* session stop reason=idle; the owner is removed only if it is still ours */
    cp->lib_open = 0;
    cp->state = CPS_RELEASED;
    cp->st.idle_releases++;
    cp->kf_pending = 0;
    cp->wait_key = 1;
    cp->wait_requested = 0;
}

int cluster_producer_config(cluster_producer *cp, const uint8_t *avcc, size_t n)
{
    int r, changed;
    cp->st.configs_in++;
    if (!cluster_avcc_config_ok(avcc, n, NULL) || n > PMCP_CFG_CACHE_MAX) {
        lg(cp, CP_LOG_WARN, "config of %lu bytes refused (not an avcC or above %u bytes)", (unsigned long)n, PMCP_CFG_CACHE_MAX);
        return CP_E_INVAL;
    }
    changed = !cp->have_cfg || n != cp->cfg_len || memcmp(avcc, cp->cfg_cache, n) != 0;
    if (changed) {
        if (cp->have_cfg) {
            lg(cp, CP_LOG_INFO, "config changed (%lu bytes): keyframe requested, waiting for it", (unsigned long)n);
            if (cp->cfg_hex_logged < CLUSTER_CFG_HEX_LOGS) {
                /* visit 6: the phone flips between two SPS of the same size; which field changes decides whether a wait is needed */
                cp->cfg_hex_logged++;
                log_hex(cp, "avcC was", cp->cfg_cache, cp->cfg_len);
                log_hex(cp, "avcC now", avcc, n);
            }
            begin_wait(cp, "config", 1);   /* the phone sends P frames after a new avcC: ask for the IDR at once (visit 6) */
        } else {
            lg(cp, CP_LOG_INFO, "config %lu bytes, profile %u level %u, NAL length %u", (unsigned long)n, avcc[1], avcc[3],
               (unsigned)(avcc[4] & 3) + 1);
        }
        memcpy(cp->cfg_cache, avcc, n);
        cp->cfg_len = (uint32_t)n;
    }
    cp->have_cfg = 1;
    if (cp->state != CPS_ACTIVE) return CP_DROPPED;   /* cached: published at the next start */
    check_gen(cp);
    r = pmcp_producer_write_config(&cp->lib, avcc, (uint32_t)n);
    if (r == PMCP_E_PREEMPTED) { on_preempted(cp); return CP_E_PREEMPTED; }
    if (r != PMCP_OK) return CP_E_IO;
    cp->st.configs_out++;
    return CP_OK;
}

int cluster_producer_frame(cluster_producer *cp, const uint8_t *au, size_t n, uint64_t ntp, int keyframe)
{
    int r;
    uint32_t g;
    pmcp_ring *ring;
    cp->st.frames_in++;
    cp->last_frame_ms = now_ms(cp);
    if (!cp->have_cfg) {
        cp->st.drop_no_config++;
        if (!cp->logged_no_cfg) {
            cp->logged_no_cfg = 1;
            lg(cp, CP_LOG_WARN, "frame before the first config: dropped (further ones counted only)");
        }
        return CP_DROPPED;
    }
    if (cp->state == CPS_RELEASED) {
        /* frames again after an idle release: take the owner back, cached avcC first, then wait for an IDR */
        r = do_start(cp, "idle-retake", !keyframe);
        if (r == CP_OK) {
            cp->st.idle_retakes++;
            lg(cp, CP_LOG_INFO, "frames again: owner retaken after the idle release");
        } else {
            lg(cp, CP_LOG_INFO, "frames again, but the owner was not retaken (%s): the caller retries",
               r == CP_E_BUSY ? "another live source owns it" : r == CP_E_NORING ? "no ring" : "I/O error");
        }
    }
    if (cp->state != CPS_ACTIVE) { cp->st.drop_not_owner++; return CP_DROPPED; }
    if (pmcp_producer_check_owner(&cp->lib) == PMCP_E_PREEMPTED) { on_preempted(cp); return CP_E_PREEMPTED; }
    ring = cp->lib.map.ring;
    g = ring->generation;                         /* read ONCE: it decides the wait and the avcC below */
    if (g != cp->gen_seen || (g != cp->lib.seen_ring_gen && !cp->wait_key)) gen_change(cp, g);
    if (cp->wait_key && !keyframe) {
        cp->st.drop_wait_key++;
        if (!cp->wait_requested) { cp->wait_requested = 1; request_kf(cp, "wait-keyframe"); }
        return CP_DROPPED;
    }
    if (n == 0 || n > PMCP_RING_SLOT_DATA_MAX) {
        cp->st.drop_too_big++;
        begin_wait(cp, "frame-size", 1);
        return CP_E_INVAL;
    }
    /* what pmcp_producer_write_frame() does, but with the generation read above: the avcC goes in only before a keyframe */
    if (g != cp->lib.seen_ring_gen || cp->lib.cfg_pending) {
        pmcp_ring_publish(ring, PMCP_RING_TYPE_CONFIG, cp->cfg_cache, cp->cfg_len, 0, 0, 0);
        cp->lib.seen_ring_gen = g;
        cp->lib.cfg_pending = 0;
        cp->st.configs_out++;
    }
    cp->lib.frame_no++;
    pmcp_ring_publish(ring, PMCP_RING_TYPE_FRAME, au, (uint32_t)n,
#ifndef PMCP_RING_NO_KEYFLAG
                      keyframe ? PMCP_RING_FLAG_KEY : 0u,
#else
                      0u,
#endif
                      cp->lib.frame_no, ntp);
    cp->st.frames_out++;
    if (keyframe) {
        cp->st.keyframes_out++;
        cp->wait_key = 0;
        cp->wait_requested = 0;
        cp->kf_pending = 0;                       /* a keyframe answers every pending request */
        cp->since_key = 0;
    } else if (cp->cfg.keyframe_frames && ++cp->since_key >= cp->cfg.keyframe_frames) {
        cp->since_key = 0;
        request_kf(cp, "periodic");
    }
    return CP_OK;
}

void cluster_producer_stream_error(cluster_producer *cp, const char *why)
{
    if (cp->state != CPS_ACTIVE) return;
    begin_wait(cp, why, 1);
}

int cluster_producer_tick(cluster_producer *cp)
{
    uint64_t idle = now_ms(cp) - cp->last_frame_ms;
    if (cp->state == CPS_ACTIVE) {
        if (pmcp_producer_check_owner(&cp->lib) == PMCP_E_PREEMPTED) { on_preempted(cp); return CP_E_PREEMPTED; }
        if (idle >= cp->cfg.owner_idle_ms) {
            release_idle(cp, idle);
            return CP_OK;
        }
        check_gen(cp);
        if (pmcp_idr_poll_consume(cp->idr_path)) {
            cp->st.idr_files++;
            request_kf(cp, "consumer");
        }
    } else if ((cp->state == CPS_BUSY || cp->state == CPS_PREEMPTED) && idle >= cp->cfg.owner_idle_ms) {
        lg(cp, CP_LOG_INFO, "no frame for %lu ms while %s: no more retakes until frames come again", (unsigned long)idle,
           cluster_producer_state_name(cp->state));
        cp->state = CPS_RELEASED;
    }
    fire_pending(cp);
    return CP_OK;
}

void cluster_producer_stop(cluster_producer *cp, const char *reason)
{
    int was = cp->state;
    if (cp->lib_open) {
        pmcp_producer_close(&cp->lib, reason);   /* session stop if still open; owner released only if still ours */
        cp->lib_open = 0;
    }
    if (was == CPS_ACTIVE)
        lg(cp, CP_LOG_INFO, "session stop (%s), owner released", reason ? reason : "done");
    cp->state = CPS_IDLE;
    cp->kf_pending = 0;
    cp->wait_key = 1;
    cp->wait_requested = 0;
}
