/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Soft ducking: gain ramp and the music sink in front of the real one, see softduck.h. */
#include "softduck.h"

#include <stdlib.h>
#include <string.h>

#define Q30_UNITY (1u << 30)

static uint32_t q30_of(unsigned q15) { return (uint32_t)(q15 > SD_UNITY ? SD_UNITY : q15) << 15; }

void sd_ramp_init(sd_ramp *g, unsigned q15)
{
    g->cur = g->target = q30_of(q15);
    g->step = 0;
    g->left = 0;
}

void sd_ramp_to(sd_ramp *g, unsigned q15, uint32_t frames)
{
    g->target = q30_of(q15);
    if (!frames || g->cur == g->target) {
        g->cur = g->target;
        g->step = 0;
        g->left = 0;
        return;
    }
    g->step = (int32_t)(((int64_t)g->target - (int64_t)g->cur) / (int64_t)frames);
    g->left = frames;
}

unsigned sd_ramp_gain(const sd_ramp *g) { return (unsigned)(g->cur >> 15); }
unsigned sd_ramp_target(const sd_ramp *g) { return (unsigned)(g->target >> 15); }
int sd_ramp_flat_unity(const sd_ramp *g) { return !g->left && g->cur == Q30_UNITY; }

void sd_ramp_run(sd_ramp *g, int16_t *pcm, size_t frames, unsigned ch)
{
    size_t f;
    unsigned c;
    for (f = 0; f < frames; f++) {
        int32_t k;
        if (sd_ramp_flat_unity(g))
            return; /* the rest goes through as it is */
        k = (int32_t)(g->cur >> 15); /* Q15, 0..32768 */
        for (c = 0; c < ch; c++) {
            int32_t v = (int32_t)pcm[f * ch + c] * k, o;
            /* round half away from zero, symmetric for both signs (no reliance on the shift of a negative number) */
            o = v >= 0 ? (v + 16384) >> 15 : -((-v + 16384) >> 15);
            if (o > 32767)
                o = 32767;
            else if (o < -32768)
                o = -32768;
            pcm[f * ch + c] = (int16_t)o;
        }
        if (g->left) {
            g->cur = (uint32_t)((int64_t)g->cur + g->step);
            if (--g->left == 0)
                g->cur = g->target;
        }
    }
}

struct sd_sink {
    audio_sink base;
    audio_sink *inner;
    sd_ramp g;
    int pend;                 /* a change waits for its first frame */
    unsigned pend_q15, pend_ms;
    int64_t pend_at_us;
    uint64_t scaled;
    int16_t buf[SD_CHUNK * 2];
};

static int sdw_write(audio_sink *b, const int16_t *pcm, size_t frames, unsigned rate, unsigned ch, int64_t due)
{
    struct sd_sink *s = (struct sd_sink *)b;
    size_t done = 0;
    int rc = 0;
    if ((!s->pend && sd_ramp_flat_unity(&s->g)) || !rate || !ch || ch > 2)
        return sink_write(s->inner, pcm, frames, rate, ch, due);
    while (done < frames) {
        size_t n = frames - done > SD_CHUNK ? SD_CHUNK : frames - done, k = 0;
        int64_t d = due + (int64_t)((uint64_t)done * 1000000u / rate);
        memcpy(s->buf, pcm + done * ch, n * ch * sizeof(int16_t));
        if (s->pend) {
            /* the first frame due at or after the command's time: frames before it keep the gain they had */
            size_t off = 0;
            if (s->pend_at_us > d) {
                uint64_t o = ((uint64_t)(s->pend_at_us - d) * rate + 999999u) / 1000000u;
                off = o >= n ? n : (size_t)o;
            }
            if (off < n) {
                if (!sd_ramp_flat_unity(&s->g))
                    s->scaled += off;
                sd_ramp_run(&s->g, s->buf, off, ch);
                sd_ramp_to(&s->g, s->pend_q15, (uint32_t)((uint64_t)s->pend_ms * rate / 1000u));
                s->pend = 0;
                k = off;
            }
        }
        if (!sd_ramp_flat_unity(&s->g))
            s->scaled += n - k;
        sd_ramp_run(&s->g, s->buf + k * ch, n - k, ch);
        if (sink_write(s->inner, s->buf, n, rate, ch, d) != 0)
            rc = -1;
        done += n;
    }
    return rc;
}

static void sdw_tick(audio_sink *b, int64_t now) { sink_tick(((struct sd_sink *)b)->inner, now); }
static int64_t sdw_next_due(const audio_sink *b) { return sink_next_due(((const struct sd_sink *)b)->inner); }
static void sdw_close(audio_sink *b) { free(b); }

static const struct audio_sink_ops SD_OPS = {sdw_write, sdw_tick, sdw_next_due, sdw_close};

audio_sink *sd_sink_open(audio_sink *inner, unsigned q15)
{
    struct sd_sink *s;
    if (!inner)
        return NULL;
    s = calloc(1, sizeof *s);
    if (!s)
        return NULL;
    s->base.ops = &SD_OPS;
    s->inner = inner;
    sd_ramp_init(&s->g, q15);
    return &s->base;
}

void sd_sink_set(audio_sink *b, unsigned q15, unsigned ramp_ms, int64_t at_us)
{
    struct sd_sink *s = (struct sd_sink *)b;
    s->pend = 1;
    s->pend_q15 = q15 > SD_UNITY ? SD_UNITY : q15;
    s->pend_ms = ramp_ms;
    s->pend_at_us = at_us;
}

unsigned sd_sink_gain(const audio_sink *b) { return sd_ramp_gain(&((const struct sd_sink *)b)->g); }

unsigned sd_sink_target(const audio_sink *b)
{
    const struct sd_sink *s = (const struct sd_sink *)b;
    return s->pend ? s->pend_q15 : sd_ramp_target(&s->g);
}

uint64_t sd_sink_frames_scaled(const audio_sink *b) { return ((const struct sd_sink *)b)->scaled; }
