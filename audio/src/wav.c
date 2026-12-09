/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "wav.h"
#include <stdlib.h>
#include <string.h>

static void le16(uint8_t *p, unsigned v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void le32(uint8_t *p, uint32_t v) { le16(p, v & 0xffffu); le16(p + 2, v >> 16); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static unsigned rd16(const uint8_t *p) { return (unsigned)p[0] | (unsigned)p[1] << 8; }

static void header(uint8_t h[44], unsigned rate, unsigned ch, uint64_t frames)
{
    uint64_t data = frames * ch * 2u;
    if (data > 0xffffffd0u) data = 0xffffffd0u;
    memcpy(h, "RIFF", 4); le32(h + 4, (uint32_t)(36 + data)); memcpy(h + 8, "WAVEfmt ", 8);
    le32(h + 16, 16); le16(h + 20, 1); le16(h + 22, ch); le32(h + 24, rate); le32(h + 28, rate * ch * 2u);
    le16(h + 32, ch * 2u); le16(h + 34, 16); memcpy(h + 36, "data", 4); le32(h + 40, (uint32_t)data);
}

int wav_writer_open(wav_writer *w, const char *path, unsigned rate, unsigned channels)
{
    uint8_t h[44];
    memset(w, 0, sizeof *w);
    if (rate == 0 || channels == 0 || channels > 8) return -1;
    w->f = fopen(path, "wb");
    if (!w->f) return -1;
    w->rate = rate; w->channels = channels;
    header(h, rate, channels, 0);
    if (fwrite(h, 1, 44, w->f) != 44) { fclose(w->f); w->f = NULL; return -1; }
    return 0;
}

int wav_writer_put(wav_writer *w, const int16_t *pcm, size_t frames)
{
    uint8_t buf[1024];
    size_t n = frames * w->channels, i = 0;
    if (!w->f) return -1;
    while (i < n) {
        size_t k = 0;
        for (; k < sizeof buf / 2 && i < n; k++, i++) le16(buf + 2 * k, (uint16_t)pcm[i]);
        if (fwrite(buf, 2, k, w->f) != k) return -1;
    }
    w->frames += frames;
    return 0;
}

int wav_writer_close(wav_writer *w)
{
    uint8_t h[44];
    int r = 0;
    if (!w->f) return -1;
    header(h, w->rate, w->channels, w->frames);
    if (fseek(w->f, 0, SEEK_SET) != 0 || fwrite(h, 1, 44, w->f) != 44) r = -1;
    if (fclose(w->f) != 0) r = -1;
    w->f = NULL;
    return r;
}

int wav_reader_open(wav_reader *r, const char *path)
{
    uint8_t h[12], ck[8], fmt[16];
    int have_fmt = 0;
    memset(r, 0, sizeof *r);
    r->f = fopen(path, "rb");
    if (!r->f) return -1;
    if (fread(h, 1, 12, r->f) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) goto bad;
    for (;;) {
        uint32_t len;
        if (fread(ck, 1, 8, r->f) != 8) goto bad;
        len = rd32(ck + 4);
        if (!memcmp(ck, "fmt ", 4)) {
            if (len < 16 || fread(fmt, 1, 16, r->f) != 16) goto bad;
            if (len > 16 && fseek(r->f, (long)(len - 16 + (len & 1)), SEEK_CUR) != 0) goto bad;
            /* 1 = PCM, 0xfffe = extensible (ffmpeg writes it for some layouts) */
            if ((rd16(fmt) != 1 && rd16(fmt) != 0xfffe) || rd16(fmt + 14) != 16) goto bad;
            r->channels = rd16(fmt + 2); r->rate = rd32(fmt + 4);
            if (r->channels == 0 || r->channels > 8 || r->rate == 0) goto bad;
            have_fmt = 1;
        } else if (!memcmp(ck, "data", 4)) {
            if (!have_fmt) goto bad;
            r->frames_left = len / (2u * r->channels);
            if (len == 0xffffffffu || len == 0) r->frames_left = UINT64_MAX / 4; /* streamed: read to EOF */
            return 0;
        } else if (fseek(r->f, (long)(len + (len & 1)), SEEK_CUR) != 0) goto bad;
    }
bad:
    fclose(r->f);
    r->f = NULL;
    return -1;
}

long wav_reader_get(wav_reader *r, int16_t *pcm, size_t frames)
{
    uint8_t buf[1024];
    size_t want, got = 0;
    if (!r->f) return -1;
    if (frames > r->frames_left) frames = (size_t)r->frames_left;
    want = frames * r->channels;
    while (got < want) {
        size_t k = want - got > sizeof buf / 2 ? sizeof buf / 2 : want - got;
        size_t n = fread(buf, 2, k, r->f);
        for (size_t i = 0; i < n; i++) pcm[got + i] = (int16_t)rd16(buf + 2 * i);
        got += n;
        if (n < k) break;
    }
    got -= got % r->channels;
    r->frames_left -= got / r->channels;
    return (long)(got / r->channels);
}

void wav_reader_close(wav_reader *r)
{
    if (r->f) fclose(r->f);
    r->f = NULL;
}

int wav_read_all(const char *path, int16_t **pcm, size_t *frames, unsigned *rate, unsigned *channels)
{
    wav_reader r;
    size_t cap = 48000, n = 0;
    int16_t *b;
    if (wav_reader_open(&r, path) != 0) return -1;
    b = malloc(cap * r.channels * sizeof *b);
    for (;;) {
        long k;
        if (!b) { wav_reader_close(&r); return -1; }
        if (n == cap) {
            int16_t *nb = realloc(b, cap * 2 * r.channels * sizeof *b);
            if (!nb) { free(b); wav_reader_close(&r); return -1; }
            b = nb; cap *= 2;
        }
        k = wav_reader_get(&r, b + n * r.channels, cap - n);
        if (k < 0) { free(b); wav_reader_close(&r); return -1; }
        if (k == 0) break;
        n += (size_t)k;
    }
    *pcm = b; *frames = n; *rate = r.rate; *channels = r.channels;
    wav_reader_close(&r);
    return 0;
}
