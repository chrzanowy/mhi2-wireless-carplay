/* SPDX-License-Identifier: GPL-3.0-or-later */
/* video_file backend: writes what the decoder would get (SPS/PPS and access units, Annex B) into a file. Host tests compare it
 * with the stream the phone sent; on the unit it can serve as a capture for diagnostics. Never busy. */
#include "video_sink.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    video_sink base;
    char path[256];
    FILE *f;
    int opened_once;
} vfile;

static int vf_open(video_sink *s, const video_format *fmt)
{
    vfile *v = (vfile *)s;
    (void)fmt;
    if (v->f)
        return VS_OK;
    v->f = fopen(v->path, v->opened_once ? "ab" : "wb");
    if (!v->f)
        return VS_ERR;
    v->opened_once = 1;
    return VS_OK;
}

static int vf_decode(video_sink *s, const uint8_t *p, size_t n, int config)
{
    vfile *v = (vfile *)s;
    (void)config;
    if (!v->f)
        return -1;
    return fwrite(p, 1, n, v->f) == n ? 0 : -1;
}

static int vf_show(video_sink *s, int on)
{
    (void)s;
    (void)on;
    return 0;
}

static void vf_close(video_sink *s, const char *why)
{
    vfile *v = (vfile *)s;
    (void)why;
    if (v->f)
        fclose(v->f);
    v->f = NULL;
}

static void vf_release(video_sink *s) { vf_close(s, "release"); }

static void vf_destroy(video_sink *s)
{
    vf_close(s, "destroy");
    free(s);
}

static const struct video_sink_ops VF_OPS = {"file", vf_open, vf_decode, vf_show, vf_close, vf_release, vf_destroy, NULL};

video_sink *video_file_create(const char *path, char *err, size_t errcap)
{
    vfile *v;
    if (!path || !*path || strlen(path) >= sizeof v->path) {
        snprintf(err, errcap, "video_file: path missing or too long");
        return NULL;
    }
    v = calloc(1, sizeof *v);
    if (!v) {
        snprintf(err, errcap, "video_file: out of memory");
        return NULL;
    }
    strcpy(v->path, path);
    v->base.ops = &VF_OPS;
    return &v->base;
}
