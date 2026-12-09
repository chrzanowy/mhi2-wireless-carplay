/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "codec.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct codec_dec {
    const struct codec_backend *be;
    void *st;
    unsigned rate, ch;
    size_t frame;             /* frames of the last good packet (concealment length) */
    int16_t *last;            /* last good output, for the generic AAC concealment */
    unsigned conceal_run;
};

static const unsigned aac_rates[] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350 };

int codec_aac_lc_asc(unsigned rate, unsigned channels, uint8_t asc[2])
{
    for (unsigned i = 0; i < sizeof aac_rates / sizeof aac_rates[0]; i++)
        if (aac_rates[i] == rate && channels >= 1 && channels <= 7) {
            asc[0] = (uint8_t)(2u << 3 | i >> 1);
            asc[1] = (uint8_t)((i & 1u) << 7 | channels << 3);
            return 0;
        }
    return -1;
}

static void seterr(char *err, size_t cap, const char *m) { if (err && cap) snprintf(err, cap, "%s", m); }

/* PCM 16-bit big endian (the AirPlay linear PCM formats): one packet = whole frames, only the byte order changes */
struct pcm_st { unsigned ch; };
static int pcm_dec(void *st, const uint8_t *in, size_t n, int16_t *pcm, size_t cap, unsigned *ch_out)
{
    const struct pcm_st *p = st;
    size_t frames = n / (2u * p->ch), i;
    if (n % (2u * p->ch) || frames > cap) return -1;
    for (i = 0; i < frames * p->ch; i++) pcm[i] = (int16_t)(uint16_t)((unsigned)in[2 * i] << 8 | in[2 * i + 1]);
    *ch_out = p->ch;
    return (int)frames;
}
static void pcm_close(void *st) { free(st); }
const struct codec_backend codec_pcm_backend = { "pcm-be", pcm_dec, NULL, pcm_close };

codec_dec *codec_dec_open(const struct codec_dec_cfg *c, char *err, size_t errcap)
{
    codec_dec *d = calloc(1, sizeof *d);
    uint8_t asc[2];
    char e2[96] = "";
    if (!d) return NULL;
    if (c->codec == AUDIO_CODEC_AAC_LC) {
        const uint8_t *a = c->asc;
        size_t al = c->asc_len;
        if (!a || !al) {
            if (codec_aac_lc_asc(c->rate, c->channels, asc) != 0) { seterr(err, errcap, "aac: no frequency index for rate"); free(d); return NULL; }
            a = asc; al = 2;
        }
        d->frame = 1024;
        if (c->aac_backend == AAC_BACKEND_NVMEDIA || c->aac_backend == AAC_BACKEND_AUTO) {
            d->st = codec_nvmedia_open(a, al, &d->rate, &d->ch, e2, sizeof e2);
            if (d->st) d->be = &codec_nvmedia_backend;
            else if (c->aac_backend == AAC_BACKEND_NVMEDIA) { seterr(err, errcap, e2); free(d); return NULL; }
        }
        if (!d->st) {
            d->st = codec_faad_open(a, al, &d->rate, &d->ch, err, errcap);
            if (!d->st) { free(d); return NULL; }
            d->be = &codec_faad_backend;
        }
    } else if (c->codec == AUDIO_CODEC_OPUS) {
        d->rate = c->out_rate ? c->out_rate : c->rate;
        d->ch = c->channels;
        d->st = codec_opus_dec_open(d->rate, d->ch, err, errcap);
        if (!d->st) { free(d); return NULL; }
        d->be = &codec_opus_backend;
        d->frame = d->rate / 50;
    } else if (c->codec == AUDIO_CODEC_PCM) {
        struct pcm_st *p;
        if (c->channels < 1 || c->channels > CODEC_MAX_CH || !c->rate) { seterr(err, errcap, "pcm: format"); free(d); return NULL; }
        p = calloc(1, sizeof *p);
        if (!p) { free(d); return NULL; }
        p->ch = c->channels;
        d->st = p;
        d->be = &codec_pcm_backend;
        d->rate = c->rate;
        d->ch = c->channels;
        d->frame = c->rate / 50;
    } else { seterr(err, errcap, "unknown codec"); free(d); return NULL; }
    if (d->ch == 0 || d->ch > CODEC_MAX_CH) { seterr(err, errcap, "unsupported channel count"); codec_dec_close(d); return NULL; }
    d->last = calloc(CODEC_MAX_FRAMES * CODEC_MAX_CH, sizeof *d->last);
    if (!d->last) { codec_dec_close(d); return NULL; }
    return d;
}

unsigned codec_dec_rate(const codec_dec *d) { return d->rate; }
unsigned codec_dec_channels(const codec_dec *d) { return d->ch; }
const char *codec_dec_backend(const codec_dec *d) { return d->be->name; }

int codec_dec_decode(codec_dec *d, const uint8_t *in, size_t n, int16_t *pcm, size_t cap)
{
    unsigned ch = d->ch;
    int r;
    if (!in || n == 0) return -1;
    r = d->be->decode(d->st, in, n, pcm, cap, &ch);
    if (r < 0 || ch != d->ch) return -1;
    if (r > 0) {
        d->frame = (size_t)r;
        if (!d->be->conceal) memcpy(d->last, pcm, (size_t)r * d->ch * sizeof *pcm);
    }
    d->conceal_run = 0;
    return r;
}

int codec_dec_conceal(codec_dec *d, const uint8_t *next, size_t next_n, int16_t *pcm, size_t cap)
{
    size_t n = d->frame < cap ? d->frame : cap;
    if (d->be->conceal) return d->be->conceal(d->st, next, next_n, pcm, n);
    /* AAC: the last frame faded out linearly once, then silence */
    if (d->conceal_run++ == 0) {
        for (size_t i = 0; i < n; i++) {
            int32_t g = (int32_t)(((n - i) << 15) / n);
            for (unsigned c = 0; c < d->ch; c++) pcm[i * d->ch + c] = (int16_t)((d->last[i * d->ch + c] * g) >> 15);
        }
    } else memset(pcm, 0, n * d->ch * sizeof *pcm);
    return (int)n;
}

void codec_dec_close(codec_dec *d)
{
    if (!d) return;
    if (d->be && d->st) d->be->close(d->st);
    free(d->last);
    free(d);
}
