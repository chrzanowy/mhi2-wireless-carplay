/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Small streaming format converter for 16-bit interleaved PCM: channel map (mono <-> stereo; more channels: first two) and rate
   change. Integer down-ratios (48000 -> 16000) average blocks of input frames; any other ratio interpolates linearly between
   neighbouring frames. Cheap and state carried across calls; not a high-quality resampler (the relay avoids it where it can:
   Opus decodes straight at the output rate, AAC-LC arrives at 48 kHz). */
#ifndef AUDIO_RESAMPLE_H
#define AUDIO_RESAMPLE_H
#include <stddef.h> /* before <stdint.h>: the QNX 6.5 headers need this order */
#include <stdint.h>

typedef struct {
    unsigned in_rate, out_rate, in_ch, out_ch;
    unsigned dec;              /* integer decimation factor (0 = not used) */
    unsigned acc_n;            /* frames summed so far in the current block */
    int32_t acc[2];
    uint64_t step, phase;      /* Q32 input frames per output frame, position between prev and the next input frame */
    int16_t prev[2];
    int have_prev;
} resampler;

void   resampler_init(resampler *r, unsigned in_rate, unsigned in_ch, unsigned out_rate, unsigned out_ch);
int    resampler_is_identity(const resampler *r);
/* Upper bound of output frames for in_frames input frames. */
size_t resampler_max_out(const resampler *r, size_t in_frames);
/* Converts; returns the output frames written (never more than cap). */
size_t resampler_run(resampler *r, const int16_t *in, size_t in_frames, int16_t *out, size_t cap);
#endif
