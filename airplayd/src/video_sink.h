/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Where the main-screen video goes (stream 110). video.c drives a backend through these calls; the backend only talks to its
 * decoder or file:
 *   open     a decoder for this stream size: VS_OK, VS_BUSY (held by someone else, e.g. the wired CarPlay; video.c drops frames and
 *            tries again later without touching the session) or VS_ERR
 *   decode   one Annex B unit: config = 1 for the SPS/PPS (fed once after open and after a change), 0 for an access unit.
 *            0 ok, VS_BACKLOG (see below), else a backend code (counted; ten in a row make video.c reset the decoder)
 *   show     the layer after the first decoded frame (on = 1); off before close is the backend's own business
 *   close    hide and release the decoder (reset, resolution change); the backend stays usable
 *   release  end of the stream or of the daemon: close plus everything held per session (libKD)
 *   destroy  free the backend
 *   tick     optional, every main-loop round: queued work (video_nvss: dmdt calls waiting for the previous one)
 * Backends: video_file.c (host tests: the Annex B stream into a file), video_nvss.c (the unit's libKD + libnvss_video). */
#ifndef AP_VIDEO_SINK_H
#define AP_VIDEO_SINK_H
#include <stddef.h>
#include <stdint.h>

/* VS_BACKLOG (decode only): the decoder still answered "try again" when the backend's time budget for one frame ran out; the
 * frame was NOT taken. video.c counts it like a decode error and, when the previous frame hit the budget too, drops pictures
 * until the next IDR (so a backlogged decoder is not fed P-frames that each block the loop for the whole budget). */
enum { VS_OK = 0, VS_BUSY = 1, VS_BACKLOG = 2, VS_ERR = -1 };

typedef struct {
    unsigned width, height, fps;
} video_format;

typedef struct video_sink video_sink;
struct video_sink_ops {
    const char *name;
    int (*open)(video_sink *s, const video_format *f);
    int (*decode)(video_sink *s, const uint8_t *annexb, size_t n, int config);
    int (*show)(video_sink *s, int on);
    void (*close)(video_sink *s, const char *why);
    void (*release)(video_sink *s);
    void (*destroy)(video_sink *s);
    int (*tick)(video_sink *s);    /* optional (NULL): called on the video thread at least every 20 ms while it returns 1 (queued
                                      work of the backend: video_nvss dmdt calls), else every 500 ms; 0 = nothing queued */
};
struct video_sink {
    const struct video_sink_ops *ops;
};

/* video_file.c: the first open of the process truncates the file, later opens (after a reset) append to it. */
video_sink *video_file_create(const char *path, char *err, size_t errcap);

/* video_nvss.c */
typedef struct {
    char kd_lib[200], nvss_lib[200];  /* "" = the names and paths nvsstest tries */
    unsigned layer, output_device;
    unsigned x, y, w, h;              /* destination rectangle; w or h 0 = the stream size at 0,0 */
    unsigned fps;
    int dmdt;                         /* 1 = switch the display context ourselves (dmdt dc CTX LAYER, sc 0 CTX), restore at close */
    unsigned dmdt_ctx, dmdt_restore;
    char dmdt_path[200];
    unsigned spawn_prio;              /* QNX: dmdt starts at this priority (the main loop's), not the video thread's; 0 = inherited */
} video_nvss_cfg;
video_sink *video_nvss_create(const video_nvss_cfg *cfg, char *err, size_t errcap);
/* Exit with the video thread left running (it holds the sink): "dmdt sc 0 RESTORE" from the caller's thread, bounded (DMDT_WAIT_MS).
   Only with cfg->dmdt. */
void video_nvss_restore(const video_nvss_cfg *cfg);
#endif
