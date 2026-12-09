/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Audio codecs of wireless CarPlay, behind one small interface:
     AAC-LC decode (media, stream 102: 48 kHz stereo, 1024 frames per access unit, one raw access unit per RTP packet, configured
       from the AudioSpecificConfig, 0x11 0x90 for 48 kHz stereo). Backends chosen at run time: FAAD2 (fixed point, LC only;
       portable) or NVIDIA NvMedia audio on the unit (codec_nvmedia.c: interface and stub only, not usable yet).
     Opus decode (speech, Siri, telephony: mono 16/24/48 kHz, 20 ms) with packet loss concealment and in-band FEC.
     Opus encode (microphone uplink: 16 kHz mono, 20 ms).
     PCM (16-bit big-endian interleaved, as the /info formats offer it for streams 100/101): byte order only.
   PCM is 16-bit signed, interleaved, host byte order. */
#ifndef AUDIO_CODEC_H
#define AUDIO_CODEC_H
#include <stddef.h> /* before <stdint.h>: the QNX 6.5 headers need this order */
#include <stdint.h>

enum { AUDIO_CODEC_NONE = 0, AUDIO_CODEC_AAC_LC = 1, AUDIO_CODEC_OPUS = 2, AUDIO_CODEC_PCM = 3 };
enum { AAC_BACKEND_AUTO = 0, AAC_BACKEND_FAAD = 1, AAC_BACKEND_NVMEDIA = 2 };
#define CODEC_MAX_FRAMES 5760   /* 120 ms at 48 kHz: the largest Opus packet; AAC-LC is 1024 */
#define CODEC_MAX_CH 2

struct codec_dec_cfg {
    int codec;                 /* AUDIO_CODEC_* */
    unsigned rate, channels;   /* of the stream (SETUP) */
    unsigned out_rate;         /* Opus only: decode straight at this rate (8000/12000/16000/24000/48000); 0 = rate */
    const uint8_t *asc;        /* AAC only: AudioSpecificConfig; NULL = built from rate and channels */
    size_t asc_len;
    int aac_backend;           /* AAC_BACKEND_*; AUTO = NvMedia when present, else FAAD2 */
};

typedef struct codec_dec codec_dec;
codec_dec  *codec_dec_open(const struct codec_dec_cfg *cfg, char *err, size_t errcap);
unsigned    codec_dec_rate(const codec_dec *d);       /* output rate */
unsigned    codec_dec_channels(const codec_dec *d);   /* output channels */
const char *codec_dec_backend(const codec_dec *d);    /* "faad2", "nvmedia", "opus", "pcm-be" */
/* One packet (raw AAC access unit or Opus packet) into pcm (cap frames). Returns frames (>= 0) or -1 (bad packet: the caller
   conceals instead). A decoder may return 0 frames for its first packet (start-up delay). */
int  codec_dec_decode(codec_dec *d, const uint8_t *in, size_t n, int16_t *pcm, size_t cap);
/* Concealment of one lost packet: Opus = in-band FEC from the next packet when given, else the decoder's PLC; AAC = the last
   frame faded out once, silence after that. Returns frames written (the length of one packet). */
int  codec_dec_conceal(codec_dec *d, const uint8_t *next, size_t next_n, int16_t *pcm, size_t cap);
void codec_dec_close(codec_dec *d);

/* AudioSpecificConfig for AAC-LC (object type 2), 2 bytes. -1 for a rate without a frequency index. */
int codec_aac_lc_asc(unsigned rate, unsigned channels, uint8_t asc[2]);

typedef struct codec_enc codec_enc;
/* Opus encoder. voip = OPUS_APPLICATION_VOIP (else AUDIO); frame_ms 10/20/40/60. */
codec_enc *codec_enc_open_opus(unsigned rate, unsigned channels, unsigned bitrate, int voip, char *err, size_t errcap);
/* Exactly one frame of rate*frame_ms/1000 frames in; returns the packet length or -1. */
int  codec_enc_encode(codec_enc *e, const int16_t *pcm, size_t frames, uint8_t *out, size_t cap);
int  codec_enc_lookahead(codec_enc *e);   /* encoder delay in frames */
void codec_enc_close(codec_enc *e);

/* ---- backend plumbing (codec_faad.c, codec_opus.c, codec_nvmedia.c) */
struct codec_backend {
    const char *name;
    int  (*decode)(void *st, const uint8_t *in, size_t n, int16_t *pcm, size_t cap, unsigned *ch_out);
    int  (*conceal)(void *st, const uint8_t *next, size_t next_n, int16_t *pcm, size_t cap); /* NULL: generic repeat/silence */
    void (*close)(void *st);
};
void *codec_faad_open(const uint8_t *asc, size_t asc_len, unsigned *rate, unsigned *channels, char *err, size_t errcap);
extern const struct codec_backend codec_faad_backend;
void *codec_nvmedia_open(const uint8_t *asc, size_t asc_len, unsigned *rate, unsigned *channels, char *err, size_t errcap);
extern const struct codec_backend codec_nvmedia_backend;
void *codec_opus_dec_open(unsigned rate, unsigned channels, char *err, size_t errcap);
extern const struct codec_backend codec_opus_backend;
extern const struct codec_backend codec_pcm_backend;   /* in codec.c; state = the channel count */
#endif
