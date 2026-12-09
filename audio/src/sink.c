/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sink_wav and sink_tee (sink_pcm_udp is in sink_udp.c). */
#include "sink.h"
#include "resample.h"
#include "wav.h"
#include <stdlib.h>
#include <string.h>

struct sink_wav {
    audio_sink base;
    char *path;
    wav_writer w;
    int open, failed;
    resampler rs;
    int16_t *tmp;
    size_t tmp_cap;
};

static int wav_write(audio_sink *s, const int16_t *pcm, size_t frames, unsigned rate, unsigned ch, int64_t due)
{
    struct sink_wav *w = (struct sink_wav *)s;
    (void)due;
    if (w->failed) return -1;
    if (!w->open) {
        if (wav_writer_open(&w->w, w->path, rate, ch) != 0) { w->failed = 1; return -1; }
        resampler_init(&w->rs, rate, ch, rate, ch);
        w->open = 1;
    }
    if (rate != w->rs.in_rate || ch != w->rs.in_ch) resampler_init(&w->rs, rate, ch, w->w.rate, w->w.channels);
    if (resampler_is_identity(&w->rs)) return wav_writer_put(&w->w, pcm, frames);
    {
        size_t need = resampler_max_out(&w->rs, frames), n;
        if (need > w->tmp_cap) {
            int16_t *t = realloc(w->tmp, need * 2 * sizeof *t);
            if (!t) return -1;
            w->tmp = t; w->tmp_cap = need;
        }
        n = resampler_run(&w->rs, pcm, frames, w->tmp, w->tmp_cap);
        return wav_writer_put(&w->w, w->tmp, n);
    }
}

static void wav_close(audio_sink *s)
{
    struct sink_wav *w = (struct sink_wav *)s;
    if (w->open) wav_writer_close(&w->w);
    free(w->tmp);
    free(w->path);
    free(w);
}

static const struct audio_sink_ops wav_ops = { wav_write, NULL, NULL, wav_close };

audio_sink *sink_wav_open(const char *path)
{
    struct sink_wav *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->path = malloc(strlen(path) + 1);
    if (!w->path) { free(w); return NULL; }
    strcpy(w->path, path);
    w->base.ops = &wav_ops;
    return &w->base;
}

uint64_t sink_wav_frames(const audio_sink *s) { return ((const struct sink_wav *)s)->w.frames; }

struct sink_tee { audio_sink base; audio_sink *a, *b; };

static int tee_write(audio_sink *s, const int16_t *pcm, size_t frames, unsigned rate, unsigned ch, int64_t due)
{
    struct sink_tee *t = (struct sink_tee *)s;
    int r1 = sink_write(t->a, pcm, frames, rate, ch, due), r2 = sink_write(t->b, pcm, frames, rate, ch, due);
    return r1 | r2;
}
static void tee_tick(audio_sink *s, int64_t now) { struct sink_tee *t = (struct sink_tee *)s; sink_tick(t->a, now); sink_tick(t->b, now); }
static int64_t tee_next(const audio_sink *s)
{
    const struct sink_tee *t = (const struct sink_tee *)s;
    int64_t x = sink_next_due(t->a), y = sink_next_due(t->b);
    return x < y ? x : y;
}
static void tee_close(audio_sink *s) { struct sink_tee *t = (struct sink_tee *)s; sink_close(t->a); sink_close(t->b); free(t); }
static const struct audio_sink_ops tee_ops = { tee_write, tee_tick, tee_next, tee_close };

audio_sink *sink_tee_open(audio_sink *a, audio_sink *b)
{
    struct sink_tee *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->base.ops = &tee_ops; t->a = a; t->b = b;
    return &t->base;
}
