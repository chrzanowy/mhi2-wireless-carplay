/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Rate stretcher of the music rate servo (visit 6 live drive, 2026-12-04): plays a stream a few hundred to a few thousand ppm slower
   or faster by linear interpolation, with the state carried across packets (the read position and the last input frame), so a
   packet border has no click and no sample is ever duplicated or dropped in a burst: the output is N * (1 + ppm / 1e6) frames per N
   input frames on average (a fraction accumulates in the position). ppm > 0 = longer output = slower playback. At ppm 0 the output is
   the input, frame for frame. Format: 16-bit interleaved, 1 or 2 channels. */
#ifndef AUDIO_STRETCH_H
#define AUDIO_STRETCH_H
#include <stddef.h> /* before <stdint.h>: the QNX 6.5 headers need this order */
#include <stdint.h>

typedef struct {
    unsigned ch;
    int64_t pos;               /* Q32: position of the next output frame in input frames, relative to the next packet's frame 0 */
    int16_t last[2];           /* the last input frame of the previous packet (position -1) */
    int have_last;
} stretcher;

void   stretch_init(stretcher *s, unsigned channels);
/* Upper bound of output frames for in_frames input frames at |ppm| <= 20000. */
size_t stretch_max_out(size_t in_frames);
/* Converts one packet at ppm (clamped to +-20000); returns the output frames written (never more than cap). */
size_t stretch_run(stretcher *s, int ppm, const int16_t *in, size_t in_frames, int16_t *out, size_t cap);
#endif
