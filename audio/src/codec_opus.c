/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Opus backend (libopus, BSD-3-Clause, fixed point, built by fetch-codecs.sh): decoder with PLC and in-band FEC, and the encoder of
   the microphone uplink. */
#include "codec.h"
#include <opus.h>
#include <stdio.h>
#include <stdlib.h>

struct opus_dec_st { OpusDecoder *d; unsigned rate, ch; int last_frames; };

void *codec_opus_dec_open(unsigned rate, unsigned channels, char *err, size_t errcap)
{
    struct opus_dec_st *s;
    int e = 0;
    if (channels < 1 || channels > 2) { snprintf(err, errcap, "opus: channels"); return NULL; }
    s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->d = opus_decoder_create((opus_int32)rate, (int)channels, &e);
    if (!s->d || e != OPUS_OK) { snprintf(err, errcap, "opus: decoder create failed (%d)", e); free(s); return NULL; }
    s->rate = rate; s->ch = channels; s->last_frames = (int)rate / 50;
    return s;
}

static int opus_dec(void *st, const uint8_t *in, size_t n, int16_t *pcm, size_t cap, unsigned *ch_out)
{
    struct opus_dec_st *s = st;
    int r;
    if (n > 1500) return -1;
    if (cap > (size_t)s->rate * 120 / 1000) cap = (size_t)s->rate * 120 / 1000;
    r = opus_decode(s->d, in, (opus_int32)n, pcm, (int)cap, 0);
    if (r < 0) return -1;
    if (r > 0) s->last_frames = r;
    *ch_out = s->ch;
    return r;
}

static int opus_conceal(void *st, const uint8_t *next, size_t next_n, int16_t *pcm, size_t cap)
{
    struct opus_dec_st *s = st;
    int want = s->last_frames, r = -1;
    if ((size_t)want > cap) want = (int)cap;
    if (next && next_n > 0 && next_n <= 1500) r = opus_decode(s->d, next, (opus_int32)next_n, pcm, want, 1); /* FEC (or PLC) */
    if (r < 0) r = opus_decode(s->d, NULL, 0, pcm, want, 0);
    if (r < 0) { for (int i = 0; i < want * (int)s->ch; i++) pcm[i] = 0; r = want; }
    return r;
}

static void opus_close(void *st)
{
    struct opus_dec_st *s = st;
    opus_decoder_destroy(s->d);
    free(s);
}

const struct codec_backend codec_opus_backend = { "opus", opus_dec, opus_conceal, opus_close };

struct codec_enc { OpusEncoder *e; unsigned rate, ch; };

codec_enc *codec_enc_open_opus(unsigned rate, unsigned channels, unsigned bitrate, int voip, char *err, size_t errcap)
{
    codec_enc *c = calloc(1, sizeof *c);
    int e = 0;
    if (!c) return NULL;
    c->e = opus_encoder_create((opus_int32)rate, (int)channels, voip ? OPUS_APPLICATION_VOIP : OPUS_APPLICATION_AUDIO, &e);
    if (!c->e || e != OPUS_OK) { snprintf(err, errcap, "opus: encoder create failed (%d)", e); free(c); return NULL; }
    c->rate = rate; c->ch = channels;
    if (bitrate) opus_encoder_ctl(c->e, OPUS_SET_BITRATE((opus_int32)bitrate));
    opus_encoder_ctl(c->e, OPUS_SET_COMPLEXITY(5));   /* Cortex-A9 budget; 10 is the library default */
    opus_encoder_ctl(c->e, OPUS_SET_INBAND_FEC(1));
    opus_encoder_ctl(c->e, OPUS_SET_PACKET_LOSS_PERC(5));
    return c;
}

int codec_enc_encode(codec_enc *c, const int16_t *pcm, size_t frames, uint8_t *out, size_t cap)
{
    int r = opus_encode(c->e, pcm, (int)frames, out, (opus_int32)cap);
    return r < 0 ? -1 : r;
}

int codec_enc_lookahead(codec_enc *c)
{
    opus_int32 la = 0;
    opus_encoder_ctl(c->e, OPUS_GET_LOOKAHEAD(&la));
    return (int)la;
}

void codec_enc_close(codec_enc *c)
{
    if (!c) return;
    opus_encoder_destroy(c->e);
    free(c);
}
