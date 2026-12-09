/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "resample.h"
#include <string.h>

void resampler_init(resampler *r, unsigned in_rate, unsigned in_ch, unsigned out_rate, unsigned out_ch)
{
    memset(r, 0, sizeof *r);
    r->in_rate = in_rate ? in_rate : 1; r->out_rate = out_rate ? out_rate : r->in_rate;
    r->in_ch = in_ch ? in_ch : 1; r->out_ch = out_ch > 1 ? 2 : 1;
    if (r->in_rate > r->out_rate && r->in_rate % r->out_rate == 0) r->dec = r->in_rate / r->out_rate;
    r->step = ((uint64_t)r->in_rate << 32) / r->out_rate;
}

int resampler_is_identity(const resampler *r)
{ return r->in_rate == r->out_rate && r->in_ch == r->out_ch && r->in_ch <= 2; }

size_t resampler_max_out(const resampler *r, size_t in_frames)
{ return (size_t)(((uint64_t)in_frames * r->out_rate + r->in_rate - 1) / r->in_rate) + 2; }

static void frame_in(const resampler *r, const int16_t *in, size_t i, int16_t f[2])
{
    const int16_t *p = in + i * r->in_ch;
    if (r->out_ch == 1) f[0] = r->in_ch == 1 ? p[0] : (int16_t)(((int32_t)p[0] + p[1]) >> 1);
    else { f[0] = p[0]; f[1] = r->in_ch == 1 ? p[0] : p[1]; }
}

size_t resampler_run(resampler *r, const int16_t *in, size_t in_frames, int16_t *out, size_t cap)
{
    size_t o = 0;
    unsigned c, oc = r->out_ch;
    if (r->in_rate == r->out_rate) {
        for (size_t i = 0; i < in_frames && o < cap; i++, o++) frame_in(r, in, i, out + o * oc);
        return o;
    }
    if (r->dec) {
        for (size_t i = 0; i < in_frames; i++) {
            int16_t f[2];
            frame_in(r, in, i, f);
            for (c = 0; c < oc; c++) r->acc[c] += f[c];
            if (++r->acc_n == r->dec) {
                if (o < cap) { for (c = 0; c < oc; c++) out[o * oc + c] = (int16_t)(r->acc[c] / (int32_t)r->dec); o++; }
                r->acc_n = 0; r->acc[0] = r->acc[1] = 0;
            }
        }
        return o;
    }
    /* linear: output frames at position phase (Q32) between prev (0) and the current input frame (1 << 32) */
    for (size_t i = 0; i < in_frames; i++) {
        int16_t f[2];
        frame_in(r, in, i, f);
        if (!r->have_prev) { memcpy(r->prev, f, sizeof f); r->have_prev = 1; r->phase = 0; continue; }
        while (r->phase < (1ull << 32)) {
            if (o >= cap) break;
            int64_t a = (int64_t)(r->phase >> 16); /* Q16 */
            for (c = 0; c < oc; c++) out[o * oc + c] = (int16_t)(r->prev[c] + (((int64_t)(f[c] - r->prev[c]) * a) >> 16));
            o++;
            r->phase += r->step;
        }
        if (r->phase < (1ull << 32)) r->phase = 1ull << 32;   /* output full: the rest of this step is dropped */
        r->phase -= 1ull << 32;
        memcpy(r->prev, f, sizeof f);
    }
    return o;
}
