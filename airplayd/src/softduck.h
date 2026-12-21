/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Soft ducking (duck_mode = soft, IPC.md "Ducking"): airplayd lowers its own music under a navigation prompt instead of asking the
 * HMI (whose connection 155 pauses the music on this car). Two parts, both on the audio thread:
 *   sd_ramp   a gain in fixed point (Q30 state, Q15 per frame, int32 arithmetic only) that moves linearly, frame by frame, from
 *             where it is to a target over a number of frames: no click, never louder than the input (gain <= 1.0), clipping-safe
 *   sd_sink   a sink in front of the music stream's own sink (nvaudio MPL5, or wav in tests). The relay hands it each decoded
 *             block at the block's play-out time (jitter.h: due_us); it applies the gain and passes the block on. A gain change
 *             carries the time it was asked for (at_us, the main loop's clock = the relay's clock): it starts at the first frame due
 *             at or after that time, sample exact inside a block as it is handed over, so the ramp follows the phone's command, not
 *             the 1000 ms of the jitter buffer (that delay lies before the decode). The gain is applied at the hand-off to the sink,
 *             not at play-out: after it come the nvaudio sample ring (ring_ms, default 500 ms) and libnvaudio's queue. The prompt
 *             (101) goes through a similar sink, so the relative alignment should hold.
 * At gain 1.0 with nothing pending the block goes through untouched (no copy). One owner (the audio thread); nothing here logs. */
#ifndef AP_SOFTDUCK_H
#define AP_SOFTDUCK_H
#include <stddef.h>
#include <stdint.h>

#include "sink.h"

#define SD_UNITY 32768u              /* gain 1.0 in Q15 */
#define SD_CHUNK 1024u               /* frames per pass through the sink's scratch buffer */

typedef struct {
    uint32_t cur, target;            /* Q30 (unity 1 << 30) */
    int32_t step;                    /* Q30 per frame while ramping */
    uint32_t left;                   /* frames of the ramp still to go */
} sd_ramp;

void sd_ramp_init(sd_ramp *g, unsigned q15);                       /* at that gain (clamped to 0..SD_UNITY), no ramp */
void sd_ramp_to(sd_ramp *g, unsigned q15, uint32_t frames);         /* from the gain now to q15 over frames (0 = at once) */
void sd_ramp_run(sd_ramp *g, int16_t *pcm, size_t frames, unsigned ch);
unsigned sd_ramp_gain(const sd_ramp *g);                            /* Q15 now */
unsigned sd_ramp_target(const sd_ramp *g);                          /* Q15 where it goes */
int sd_ramp_flat_unity(const sd_ramp *g);                           /* 1 = 1.0 and not ramping */

/* the wrapper; inner stays the caller's (closed by the caller after this one). q15 = the gain it starts with. NULL: no memory. */
audio_sink *sd_sink_open(audio_sink *inner, unsigned q15);
/* go to q15 over ramp_ms, starting at the first frame due at or after at_us (replaces a change that has not started yet) */
void sd_sink_set(audio_sink *s, unsigned q15, unsigned ramp_ms, int64_t at_us);
unsigned sd_sink_gain(const audio_sink *s);                         /* Q15 now */
unsigned sd_sink_target(const audio_sink *s);                       /* Q15 of the pending change, else of the ramp */
uint64_t sd_sink_frames_scaled(const audio_sink *s);                /* frames that went through below 1.0 or ramping */
#endif
