/* SPDX-License-Identifier: GPL-3.0-or-later */
/* AAC-LC backend: FAAD2 (GPL-2.0-or-later), built fixed point and LC only by fetch-codecs.sh. */
#include "codec.h"
#include <neaacdec.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FAAD_IN_MAX 2048

struct faad_st {
    NeAACDecHandle h;
    unsigned ch;
    unsigned char in[FAAD_IN_MAX + 16];   /* copy with zero padding: the bit reader may look a few bytes ahead */
};

void *codec_faad_open(const uint8_t *asc, size_t asc_len, unsigned *rate, unsigned *channels, char *err, size_t errcap)
{
    struct faad_st *s = calloc(1, sizeof *s);
    unsigned char a[16];
    unsigned long sr = 0;
    unsigned char ch = 0;
    NeAACDecConfigurationPtr c;
    if (!s) return NULL;
    if (asc_len < 2 || asc_len > sizeof a) { snprintf(err, errcap, "faad2: bad AudioSpecificConfig length"); free(s); return NULL; }
    if ((asc[0] >> 3) != 2) { snprintf(err, errcap, "faad2: only AAC-LC (object type 2) is built"); free(s); return NULL; }
    s->h = NeAACDecOpen();
    if (!s->h) { snprintf(err, errcap, "faad2: open failed"); free(s); return NULL; }
    c = NeAACDecGetCurrentConfiguration(s->h);
    c->defObjectType = LC;
    c->outputFormat = FAAD_FMT_16BIT;
    c->downMatrix = 0;
    c->dontUpSampleImplicitSBR = 1;
    NeAACDecSetConfiguration(s->h, c);
    memcpy(a, asc, asc_len);
    /* the result is a char: unsigned on ARM, so compare it as signed */
    if ((signed char)NeAACDecInit2(s->h, a, (unsigned long)asc_len, &sr, &ch) < 0 || sr == 0 || ch == 0 || ch > CODEC_MAX_CH) {
        snprintf(err, errcap, "faad2: AudioSpecificConfig refused");
        NeAACDecClose(s->h); free(s); return NULL;
    }
    s->ch = ch;
    *rate = (unsigned)sr; *channels = ch;
    return s;
}

static int faad_decode(void *st, const uint8_t *in, size_t n, int16_t *pcm, size_t cap, unsigned *ch_out)
{
    struct faad_st *s = st;
    NeAACDecFrameInfo fi;
    void *out = pcm;
    if (n > FAAD_IN_MAX || cap < 1024) return -1;
    memcpy(s->in, in, n);
    memset(s->in + n, 0, 16);
    memset(&fi, 0, sizeof fi);
    NeAACDecDecode2(s->h, &fi, s->in, (unsigned long)n, &out, (unsigned long)(cap * s->ch * sizeof *pcm));
    if (fi.error || (fi.samples && fi.channels != s->ch)) return -1;
    *ch_out = s->ch;
    return (int)(fi.samples / s->ch);
}

static void faad_close(void *st)
{
    struct faad_st *s = st;
    NeAACDecClose(s->h);
    free(s);
}

const struct codec_backend codec_faad_backend = { "faad2", faad_decode, NULL, faad_close };
