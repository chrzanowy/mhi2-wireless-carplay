/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "stretch.h"
#include <string.h>

void stretch_init(stretcher *s, unsigned channels)
{
    memset(s, 0, sizeof *s);
    s->ch = channels > 2 ? 2 : channels ? channels : 1;
}

size_t stretch_max_out(size_t in_frames) { return in_frames + in_frames / 40 + 4; }

size_t stretch_run(stretcher *s, int ppm, const int16_t *in, size_t in_frames, int16_t *out, size_t cap)
{
    const unsigned ch = s->ch;
    const int64_t one = (int64_t)1 << 32;
    int64_t step;
    size_t n = 0;
    if (!in_frames) return 0;
    if (ppm > 20000) ppm = 20000;
    if (ppm < -20000) ppm = -20000;
    step = one * 1000000 / (1000000 + ppm);              /* input frames per output frame */
    if (!s->have_last) s->pos = 0;
    for (;;) {
        int64_t i = s->pos >> 32;
        uint32_t f = (uint32_t)(s->pos & (one - 1));
        int16_t a[2], b[2];
        if (n >= cap || i > (int64_t)in_frames - 1) break;
        if (i == (int64_t)in_frames - 1 && f) break;      /* needs the next packet's first frame */
        for (unsigned c = 0; c < ch; c++) {
            a[c] = i < 0 ? s->last[c] : in[(size_t)i * ch + c];
            b[c] = f ? in[(size_t)(i + 1) * ch + c] : a[c];
            out[n * ch + c] = (int16_t)(a[c] + (((int64_t)b[c] - a[c]) * (int64_t)(f >> 8) >> 24));
        }
        n++;
        s->pos += step;
    }
    s->pos -= (int64_t)in_frames << 32;
    for (unsigned c = 0; c < ch; c++) s->last[c] = in[(in_frames - 1) * ch + c];
    s->have_last = 1;
    return n;
}
