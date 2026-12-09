/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Microphone uplink: PCM from a source -> (rate/channel conversion) -> Opus, 20 ms frames -> one sealed datagram per frame
   (audio_mic_send of pairing/src/audio.h, key = DataStream input key) -> the phone's dataPort (SETUP of stream 100).
   RTP: version 2, payload type = the stream type (configurable), sequence +1 and timestamp + frames per packet. On the host the
   source is a WAV file; on the unit it is libnvaudio (source_nvaudio, nvaudio.h: fragments of the microphone connection). */
#ifndef AUDIO_MIC_H
#define AUDIO_MIC_H
#include <stddef.h> /* before <stdint.h>: the QNX 6.5 headers need this order */
#include <stdint.h>
#include "audio.h"
#include "resample.h"

struct mic_cfg {
    uint8_t key[32];
    unsigned rate, channels;   /* sent format: 16000 / 1 */
    unsigned frame_ms;         /* 0 = 20 */
    unsigned bitrate;          /* 0 = 24000 */
    unsigned payload_type;     /* 0 = 100 */
    unsigned rtp_clock;        /* 0 = rate */
    uint32_t ssrc;
    uint16_t seq0;
    uint32_t ts0;
    uint64_t counter0;         /* first nonce counter */
    unsigned src_rate, src_channels;   /* format of what mic_push gets; 0 = same as rate/channels */
};
struct mic_stats { uint64_t frames_in, packets, bytes, encode_errors, send_errors; };

typedef struct mic mic;
mic *mic_open(const struct mic_cfg *cfg, audio_emit_fn emit, void *ctx, char *err, size_t errcap);
/* Source PCM in; whole 20 ms frames are encoded and sent, the rest waits. Returns packets sent or -1. */
int  mic_push(mic *m, const int16_t *pcm, size_t frames);
const struct mic_stats *mic_get_stats(const mic *m);
int  mic_lookahead(mic *m);    /* encoder delay in frames of the sent rate */
void mic_close(mic *m);

/* PCM source interface (host: WAV file; unit: libnvaudio). read returns frames, 0 at the end, -1 on error. */
typedef struct audio_source audio_source;
struct audio_source {
    long (*read)(audio_source *s, int16_t *pcm, size_t frames);
    void (*close)(audio_source *s);
    unsigned rate, channels;
};
audio_source *source_wav_open(const char *path, int loop);
#endif
