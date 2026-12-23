/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Main-screen path, see video.h. It runs on the video thread (media.h): its lines go through tlog. The record assembly follows cluster/src/cluster_rx.c (same wire format) with a larger, heap
 * allocated record buffer; the AVCC checks are cluster_rx's helpers. */
#include "video.h"

#include <stdlib.h>
#include <string.h>

#include "ap_net.h"
#include "cluster_rx.h"
#include "h264.h"
#include "tlog.h"
#include "wlcp_log.h"

int video_init(ap_video *v, video_sink *sink, const ap_video_cfg *cfg)
{
    memset(v, 0, sizeof *v);
    v->c = *cfg;
    if (!v->c.max_record)
        v->c.max_record = VIDEO_MAX_RECORD;
    if (!v->c.keyframe_min_ms)
        v->c.keyframe_min_ms = 1000;
    if (!v->c.busy_retry_ms)
        v->c.busy_retry_ms = 1000;
    if (!v->c.fps)
        v->c.fps = 30;
    v->sink = sink;
    v->rec = malloc(SCREEN_HDR + (size_t)v->c.max_record);
    v->body = malloc(v->c.max_record);
    v->annexb_cap = (size_t)v->c.max_record + 64 * 1024;
    v->annexb = malloc(v->annexb_cap);
    if (!v->rec || !v->body || !v->annexb) {
        video_free(v);
        return -1;
    }
    return 0;
}

void video_free(ap_video *v)
{
    free(v->rec);
    free(v->body);
    free(v->annexb);
    v->rec = v->body = v->annexb = NULL;
    memset(&v->dir, 0, sizeof v->dir);
}

static void close_decoder(ap_video *v, const char *why)
{
    if (v->open && v->sink)
        v->sink->ops->close(v->sink, why);
    v->open = v->shown = 0;
    v->cfg_given = 0;
}

void video_stream_start(ap_video *v, const uint8_t key[32])
{
    if (v->open)
        close_decoder(v, "new stream");
    screen_dir_init(&v->dir, key);
    v->hdr_have = v->body_need = v->body_have = v->skip = 0;
    v->skipping_frame = 0;
    v->dead = 0;
    v->active = 1;
    v->have_cfg = v->cfg_given = 0;
    v->cfg_len = 0;
    v->nal_len = 4;
    v->wait_idr = 1;
    v->busy = 0;
    v->consec_err = 0;
    v->backlog = v->backlog_logged = 0;
    wl_deadline_clear(&v->retry);
    v->kf_pending = 0;
    wl_deadline_clear(&v->kf_next);
    v->since_key = 0;
    memset(&v->fmt, 0, sizeof v->fmt);
    memset(&v->st, 0, sizeof v->st);
}

void video_stream_end(ap_video *v, const char *why)
{
    if (!v->active)
        return;
    if (v->sink) {
        if (v->open)
            v->sink->ops->close(v->sink, why);
        v->sink->ops->release(v->sink);
    }
    v->open = v->shown = v->cfg_given = 0;
    v->active = 0;
    v->kf_pending = 0;
    memset(&v->dir, 0, sizeof v->dir);
    tlog(WL_INFO,
             "video: stream end (%s): %llu records, %llu frames (%llu keyframes), %llu configs, %llu decoded, %llu decode errors, "
             "%llu resets, drops: %llu no config, %llu waiting for IDR, %llu busy, %llu malformed, %llu stale; %llu oversize, %llu "
             "keyframe requests, %llu decoder backlogs",
             why ? why : "-", v->st.records, v->st.frames, v->st.keyframes, v->st.configs, v->st.decoded, v->st.decode_errors,
             v->st.resets, v->st.drop_no_config, v->st.drop_wait_idr, v->st.drop_busy, v->st.drop_malformed, v->st.drop_stale,
             v->st.oversize, v->st.kf_requests, v->st.backlogs);
}

static void fire_keyframe(ap_video *v, uint64_t now_ms)
{
    v->kf_pending = 0;
    wl_deadline_set(&v->kf_next, now_ms, v->c.keyframe_min_ms);
    v->st.kf_requests++;
    if (strcmp(v->kf_why, "periodic")) /* main_keyframe_frames: counted (kfreq), not logged one by one, as the cluster's */
        tlog(WL_INFO, "video: keyframe request (%s)", v->kf_why);
    if (v->c.want_keyframe)
        v->c.want_keyframe(v->c.ctx, v->kf_why);
}

void video_request_keyframe(ap_video *v, const char *why, uint64_t now_ms)
{
    size_t n = strlen(why);
    if (n >= sizeof v->kf_why)
        n = sizeof v->kf_why - 1;
    memcpy(v->kf_why, why, n);
    v->kf_why[n] = 0;
    v->kf_pending = 1;
    if (!wl_deadline_waiting(&v->kf_next, now_ms))
        fire_keyframe(v, now_ms);
}

void video_tick(ap_video *v, uint64_t now_ms)
{
    if (v->active && v->kf_pending && !wl_deadline_waiting(&v->kf_next, now_ms))
        fire_keyframe(v, now_ms);
}

static void on_config(ap_video *v, const uint8_t *b, size_t n)
{
    uint8_t tmp[sizeof v->cfg];
    size_t len = 0;
    int nal = 4;
    const uint8_t *sps;
    size_t sl;
    h264_sps_info si;
    video_format f;
    memset(&si, 0, sizeof si);
    v->st.configs++;
    if (h264_avcc_to_annexb(b, n, tmp, sizeof tmp, &len, &nal) != 0) {
        v->st.drop_malformed++;
        tlog(WL_WARN, "video: VideoConfig is not a usable avcC (%lu bytes), ignored", (unsigned long)n);
        return;
    }
    memset(&f, 0, sizeof f);
    f.fps = v->c.fps;
    if (h264_avcc_first_sps(b, n, &sps, &sl) == 0 && h264_parse_sps(sps, sl, &si) == 0) {
        f.width = si.width;
        f.height = si.height;
    } else {
        f.width = v->c.fallback_w;
        f.height = v->c.fallback_h;
        tlog(WL_WARN, "video: SPS not parsed, assuming %ux%u", f.width, f.height);
    }
    if (v->open && (f.width != v->fmt.width || f.height != v->fmt.height)) {
        tlog(WL_INFO, "video: stream size %ux%u -> %ux%u, decoder closed", v->fmt.width, v->fmt.height, f.width, f.height);
        close_decoder(v, "resolution change");
    }
    if (len != v->cfg_len || memcmp(tmp, v->cfg, len))
        v->cfg_given = 0;
    if (!v->have_cfg || v->fmt.width != f.width || v->fmt.height != f.height)
        tlog(WL_INFO, "video: config %ux%u (profile %u level %u), NAL length %d", f.width, f.height, si.profile, si.level, nal);
    memcpy(v->cfg, tmp, len);
    v->cfg_len = len;
    v->nal_len = nal;
    v->fmt = f;
    v->have_cfg = 1;
    v->wait_idr = 1;
}

static void on_frame(ap_video *v, const uint8_t *b, size_t n, uint64_t now_ms)
{
    int key = 0, r;
    long al;
    v->st.frames++;
    if (!v->have_cfg) {
        v->st.drop_no_config++;
        video_request_keyframe(v, "no config", now_ms);
        return;
    }
    if (v->stale) { /* the picture waited too long in the queue: never shown late, the next IDR starts over */
        v->st.drop_stale++;
        v->wait_idr = 1;
        video_request_keyframe(v, "queue too old", now_ms);
        return;
    }
    if (!cluster_avcc_frame_ok(b, n, v->nal_len, &key)) {
        v->st.drop_malformed++;
        v->wait_idr = 1;
        video_request_keyframe(v, "malformed frame", now_ms);
        return;
    }
    if (key)
        v->st.keyframes++;
    if (!v->open) {
        if (v->busy && wl_deadline_waiting(&v->retry, now_ms)) {
            v->st.drop_busy++;
            return;
        }
        wl_deadline_set(&v->retry, now_ms, v->c.busy_retry_ms);
        r = v->sink ? v->sink->ops->open(v->sink, &v->fmt) : VS_ERR;
        if (r != VS_OK) {
            if (!v->busy) {
                v->st.busy_reports++;
                tlog(WL_WARN, "video: decoder %s: dropping frames until it can be opened (retry every %u ms)",
                         r == VS_BUSY ? "busy (wired CarPlay?)" : "not available", v->c.busy_retry_ms);
            }
            v->busy = 1;
            v->st.drop_busy++;
            return;
        }
        if (v->busy)
            tlog(WL_INFO, "%s", "video: decoder free again");
        v->busy = 0;
        v->open = 1;
        v->shown = 0;
        v->cfg_given = 0;
        v->consec_err = 0;
        v->st.opens++;
        if (!key) {
            v->wait_idr = 1;
        }
    }
    if (v->wait_idr && !key) {
        v->st.drop_wait_idr++;
        video_request_keyframe(v, "waiting for IDR", now_ms);
        return;
    }
    if (!v->cfg_given) {
        r = v->sink->ops->decode(v->sink, v->cfg, v->cfg_len, 1);
        if (r) {
            v->st.decode_errors++;
            tlog(WL_WARN, "video: SPS/PPS refused by the decoder (0x%x)", (unsigned)r);
        }
        v->cfg_given = 1;
    }
    if (h264_annexb_bound(n) > v->annexb_cap) {
        uint8_t *x = realloc(v->annexb, h264_annexb_bound(n));
        if (!x) {
            v->st.drop_malformed++;
            return;
        }
        v->annexb = x;
        v->annexb_cap = h264_annexb_bound(n);
    }
    al = h264_avcc_frame_to_annexb(b, n, v->nal_len, v->annexb, v->annexb_cap);
    if (al < 0) {
        v->st.drop_malformed++;
        return;
    }
    {
        uint64_t t0 = ap_now_ns();
        r = v->sink->ops->decode(v->sink, v->annexb, (size_t)al, 0);
        if (v->c.decoded)
            v->c.decoded(v->c.ctx, ap_now_ns() - t0);
    }
    if (r == VS_BACKLOG) {
        /* the decoder is still busy after the backend's budget: this picture was not taken. Two in a row: stop feeding it
           P-frames (each would block the loop for the whole budget again) until an IDR, through the rate-limited request */
        v->st.backlogs++;
        if (v->backlog && !v->wait_idr) {
            v->wait_idr = 1;
            video_request_keyframe(v, "decoder backlog", now_ms);
            if (!v->backlog_logged) {
                v->backlog_logged = 1;
                tlog(WL_WARN, "%s", "video: decoder still busy after its budget twice in a row: pictures dropped until the next IDR");
            }
        }
        v->backlog = 1;
    } else
        v->backlog = 0;
    if (r) {
        v->st.decode_errors++;
        if (++v->consec_err <= 3 || v->st.decode_errors % 100 == 0)
            tlog(WL_WARN, "video: decode error 0x%x (%u in a row)", (unsigned)r, v->consec_err);
        if (v->consec_err >= VIDEO_ERRORS_RESET) {
            tlog(WL_WARN, "video: %d decode errors in a row: decoder reset, waiting for an IDR", VIDEO_ERRORS_RESET);
            close_decoder(v, "decode errors");
            v->st.resets++;
            v->consec_err = 0;
            v->wait_idr = 1;
            video_request_keyframe(v, "decode errors", now_ms);
        }
        return;
    }
    v->consec_err = 0;
    v->backlog_logged = 0;
    v->st.decoded++;
    if (key) {
        v->wait_idr = 0;
        v->kf_pending = 0;
        v->since_key = 0;
    } else if (v->c.keyframe_frames && ++v->since_key >= v->c.keyframe_frames) {
        v->since_key = 0;
        video_request_keyframe(v, "periodic", now_ms);
    }
    if (!v->shown) {
        v->sink->ops->show(v->sink, 1);
        v->shown = 1;
        tlog(WL_INFO, "%s", "video: first frame decoded, layer shown");
    }
}

static int process(ap_video *v, size_t body, uint64_t now_ms)
{
    size_t bl = 0;
    unsigned op = 0;
    int r = screen_record_open(&v->dir, v->rec, SCREEN_HDR + body, v->body, v->c.max_record, &bl, &op);
    v->st.records++;
    if (r == SCREEN_E_TAG) {
        tlog(WL_ERROR, "%s", "video: bad tag on the screen stream, stream broken");
        v->dead = 1;
        return -1;
    }
    if (r == SCREEN_E_OPCODE) { /* sealed or not is unknown: the nonce sequence cannot be trusted any more */
        v->st.unknown++;
        tlog(WL_ERROR, "video: record with unknown opcode %u on the screen stream, stream broken", op);
        v->dead = 1;
        return -1;
    }
    if (r != SCREEN_OK) {
        v->st.drop_malformed++;
        return 0;
    }
    if (op == SCREEN_OP_FRAME) { /* little-endian u64, high word = seconds (as cluster_rx) */
        unsigned i;
        v->last_ntp = 0;
        for (i = 0; i < 8; i++)
            v->last_ntp |= (uint64_t)v->rec[8 + i] << (8 * i);
    }
    switch (op) {
    case SCREEN_OP_CONFIG: on_config(v, v->body, bl); break;
    case SCREEN_OP_FRAME: on_frame(v, v->body, bl, now_ms); break;
    case SCREEN_OP_KEEPALIVE: v->st.keepalives++; break;
    default: v->st.unknown++; break;
    }
    return 0;
}

int video_feed(ap_video *v, const uint8_t *p, size_t n, uint64_t now_ms)
{
    if (v->dead || !v->active)
        return -1;
    v->st.bytes += n;
    while (n) {
        size_t k;
        if (v->skip) {
            k = n < v->skip ? n : v->skip;
            v->skip -= k;
            p += k;
            n -= k;
            continue;
        }
        if (v->hdr_have < SCREEN_HDR) {
            size_t total = 0;
            k = SCREEN_HDR - v->hdr_have;
            if (k > n)
                k = n;
            memcpy(v->hdr + v->hdr_have, p, k);
            v->hdr_have += k;
            p += k;
            n -= k;
            if (v->hdr_have < SCREEN_HDR)
                return 0;
            if (screen_record_len(v->hdr, SCREEN_HDR, &total) != SCREEN_OK) {
                tlog(WL_ERROR, "%s", "video: impossible record length, stream broken");
                v->dead = 1;
                return -1;
            }
            v->body_need = total - SCREEN_HDR;
            v->body_have = 0;
            if (v->hdr[4] > SCREEN_OP_KEEPALIVE) { /* as in process(): an unknown opcode ends the stream, whatever its size */
                v->st.records++;
                v->st.unknown++;
                tlog(WL_ERROR, "video: record with unknown opcode %u on the screen stream, stream broken", v->hdr[4]);
                v->dead = 1;
                return -1;
            }
            if (v->body_need > v->c.max_record) {
                v->st.oversize++;
                v->st.records++;
                if (v->hdr[4] == SCREEN_OP_FRAME && v->body_need >= SCREEN_TAG) {
                    v->dir.counter++; /* its nonce is used up: the next sealed frame still opens */
                    v->wait_idr = 1;
                    video_request_keyframe(v, "oversize frame", now_ms);
                }
                tlog(WL_WARN, "video: record of %lu bytes above the limit, skipped", (unsigned long)v->body_need);
                v->skip = v->body_need;
                v->hdr_have = 0;
                continue;
            }
            memcpy(v->rec, v->hdr, SCREEN_HDR);
        }
        k = v->body_need - v->body_have;
        if (k > n)
            k = n;
        memcpy(v->rec + SCREEN_HDR + v->body_have, p, k);
        v->body_have += k;
        p += k;
        n -= k;
        if (v->body_have == v->body_need) {
            v->hdr_have = 0;
            if (process(v, v->body_need, now_ms))
                return -1;
        }
    }
    return 0;
}
