/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Where decoded PCM goes. A sink receives 16-bit interleaved PCM in host order with its format and the time its first frame is due
   (the relay's output clock); it converts and paces as it needs. Sinks of this module:
     sink_wav       a WAV file (host tests, diagnostics); writes at once, keeps the format of the first block
     sink_pcm_udp   route A: RTP packets of 16-bit big-endian interleaved PCM to the factory AirPlay receiver's audio socket
                    (payload type 100/101 in its SETUP; at most 1472 bytes per datagram including the 12-byte RTP header, 352 frames
                    per packet typical), own sequence numbers and timestamps, paced by the output clock
     sink_tee       the same PCM to two sinks
   Route B on the unit: sink_nvaudio (libnvaudio named connections, nvaudio.h). */
#ifndef AUDIO_SINK_H
#define AUDIO_SINK_H
#include <stddef.h> /* before <stdint.h>: the QNX 6.5 headers need this order */
#include <stdint.h>

typedef struct audio_sink audio_sink;
struct audio_sink_ops {
    /* frames of pcm (channels interleaved, rate Hz), first frame due at due_us (monotonic). 0 or -1. */
    int     (*write)(audio_sink *s, const int16_t *pcm, size_t frames, unsigned rate, unsigned channels, int64_t due_us);
    void    (*tick)(audio_sink *s, int64_t now_us);    /* send what is due; NULL = nothing to pace */
    int64_t (*next_due)(const audio_sink *s);          /* INT64_MAX = nothing pending; NULL = never */
    void    (*close)(audio_sink *s);
};
struct audio_sink { const struct audio_sink_ops *ops; };

static inline int sink_write(audio_sink *s, const int16_t *pcm, size_t frames, unsigned rate, unsigned ch, int64_t due)
{ return s->ops->write(s, pcm, frames, rate, ch, due); }
static inline void sink_tick(audio_sink *s, int64_t now) { if (s->ops->tick) s->ops->tick(s, now); }
static inline int64_t sink_next_due(const audio_sink *s) { return s->ops->next_due ? s->ops->next_due(s) : INT64_MAX; }
static inline void sink_close(audio_sink *s) { if (s) s->ops->close(s); }

audio_sink *sink_wav_open(const char *path);
uint64_t    sink_wav_frames(const audio_sink *s);

struct sink_pcm_udp_cfg {
    const char *host;          /* IPv4 dotted address of the receiver (the factory receiver: 127.0.0.1) */
    unsigned port;
    unsigned rate, channels;   /* format the receiver expects (its SETUP), e.g. 48000/2 or 16000/1 */
    unsigned frames_per_packet;/* 0 = 352; clamped so that 12 + frames * channels * 2 <= 1472 */
    unsigned payload_type;     /* RTP payload type (0 = 96) */
    uint32_t ssrc;
    uint16_t seq0;
    uint32_t ts0;
    unsigned max_queue_ms;     /* 0 = 2000: older PCM beyond this is dropped */
};
struct sink_pcm_udp_stats { uint64_t packets, bytes, send_errors, frames_in, frames_dropped, reanchors, padded; };
#define SINK_UDP_MAX_DGRAM 1472
audio_sink *sink_pcm_udp_open(const struct sink_pcm_udp_cfg *cfg, char *err, size_t errcap);
const struct sink_pcm_udp_stats *sink_pcm_udp_stats(const audio_sink *s);

audio_sink *sink_tee_open(audio_sink *a, audio_sink *b);   /* owns both; closes them */
#endif
