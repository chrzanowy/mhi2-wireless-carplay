/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Main-screen path (SETUP stream type 110): the TCP bytes of the phone's screen stream -> records ([128-byte clear header][body],
 * pairing/src/screen.h; opcode 0 sealed with the stream key, 1 VideoConfig = avcC, 2 KeepAlive) -> Annex B -> a video_sink.
 * Decoder lifecycle (facts observed in a working reference implementation):
 *   - the decoder is opened at the first picture after a config (not at start-up): with the stream size from the SPS
 *   - every config (and every open or reset) makes us wait for an IDR: other pictures are dropped and a keyframe is requested
 *   - the SPS/PPS go to the decoder once before the first picture after open and again when the config bytes change
 *   - a new size closes the decoder (it opens again at the next picture)
 *   - the layer is shown after the first decoded picture
 *   - 10 decode errors in a row: the decoder is closed (reset), we wait for an IDR and request one
 *   - busy decoder (VS_BUSY, wired CarPlay): reported once, frames dropped and counted, a new open at most every busy_retry_ms;
 *     the session goes on (audio, cluster and control are untouched); when it opens again we request an IDR
 *   - stream end (TEARDOWN, phone gone, SIGTERM): release (hide, close, libKD terminated)
 * Keyframe requests go to want_keyframe() at most once per keyframe_min_ms (default 1000); one that falls inside the window is
 * kept and fires when the window ends unless a keyframe arrived meanwhile. The caller turns it into forceKeyFrame.
 * One owner thread (media.h: the video thread); nothing here is locked. */
#ifndef AP_VIDEO_H
#define AP_VIDEO_H
#include <stddef.h>
#include <stdint.h>

#include "screen.h"
#include "video_sink.h"
#include "wl_clock.h"

#define VIDEO_MAX_RECORD (4u * 1024u * 1024u)  /* larger bodies are skipped (the reference used a 4 MiB buffer) */
#define VIDEO_ERRORS_RESET 10

typedef struct {
    unsigned max_record;          /* 0 = VIDEO_MAX_RECORD */
    unsigned keyframe_min_ms;     /* 0 = 1000 */
    unsigned keyframe_frames;     /* periodic keyframe: request one ("periodic") after this many decoded non-IDR pictures in a
                                     row (keyframe_min_ms applies); 0 = off */
    unsigned busy_retry_ms;       /* 0 = 1000 */
    unsigned fps;                 /* for the decoder (0 = 30) */
    unsigned fallback_w, fallback_h;  /* stream size when the SPS cannot be parsed */
    void (*want_keyframe)(void *ctx, const char *why);
    void (*decoded)(void *ctx, uint64_t ns);  /* optional: how long one picture decode call took (statistics) */
    void *ctx;
} ap_video_cfg;

typedef struct {
    unsigned long long bytes, records, frames, keyframes, configs, keepalives, decoded, decode_errors, resets, opens,
        drop_no_config, drop_wait_idr, drop_busy, drop_malformed, oversize, unknown, kf_requests, busy_reports,
        backlogs, /* decodes that ended at the backend's budget with the decoder still busy (VS_BACKLOG) */
        drop_stale; /* pictures dropped because their queued data was too old (stale set by the caller) */
} ap_video_stats;

typedef struct {
    ap_video_cfg c;
    video_sink *sink;
    screen_dir dir;
    uint8_t hdr[SCREEN_HDR];
    size_t hdr_have, body_need, body_have, skip;
    int skipping_frame;
    int dead;                       /* a bad tag or length: the stream must end */
    int active;
    uint8_t *rec, *body, *annexb;   /* record, opened body, Annex B copy */
    size_t annexb_cap;
    uint8_t cfg[1024];              /* SPS/PPS, Annex B */
    size_t cfg_len;
    int nal_len, have_cfg, cfg_given;
    video_format fmt;
    int open, shown, wait_idr, busy;
    unsigned consec_err;
    int backlog;                    /* the last picture decode ended with VS_BACKLOG */
    int backlog_logged;             /* one log line per backlog episode */
    int stale;                      /* set by the caller around a feed of data that waited too long: its pictures are dropped and
                                       an IDR awaited (a keyframe requested through the rate limit); configs still count */
    uint64_t last_ntp;              /* header bytes 8..15 of the last frame record: the phone's NTP time (Q32.32), statistics only */
    wl_deadline retry;            /* busy: no new open before */
    int kf_pending;
    unsigned since_key;             /* decoded non-IDR pictures since the last keyframe (keyframe_frames) */
    char kf_why[24];
    wl_deadline kf_next;          /* no new keyframe request before (unarmed = none sent yet) */
    ap_video_stats st;
} ap_video;

/* 0 ok (buffers allocated once); the sink stays the caller's. */
int video_init(ap_video *v, video_sink *sink, const ap_video_cfg *cfg);
void video_free(ap_video *v);
/* A new screen connection with its key: assembly reset, config forgotten, waiting for an IDR. */
void video_stream_start(ap_video *v, const uint8_t key[32]);
/* Bytes of the TCP stream, any chunking. 0, or -1 when the stream is broken (bad tag or length; the caller may close it). */
int video_feed(ap_video *v, const uint8_t *p, size_t n, uint64_t now_ms);
/* Pending keyframe requests (call every few hundred ms at least while a stream is active). */
void video_tick(ap_video *v, uint64_t now_ms);
/* End of the stream: release the decoder, wipe the key. */
void video_stream_end(ap_video *v, const char *why);
/* One request through the rate limit (also used by the caller, e.g. after the decoder came back). */
void video_request_keyframe(ap_video *v, const char *why, uint64_t now_ms);
#endif
