/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "mic.h"
#include "codec.h"
#include "rtp.h"
#include "wav.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MIC_FRAME_MAX 2880     /* 60 ms at 48 kHz */

struct mic {
    struct mic_cfg c;
    codec_enc *enc;
    resampler rs;
    audio_emit_fn emit;
    void *ctx;
    uint8_t hdr[AUDIO_RTP_HDR];
    uint64_t counter;
    unsigned fpp;              /* frames per packet at the sent rate */
    int16_t buf[MIC_FRAME_MAX * 2];
    size_t have;
    int16_t tmp[1024 * 2 * 4];
    struct mic_stats st;
};

mic *mic_open(const struct mic_cfg *cfg, audio_emit_fn emit, void *ctx, char *err, size_t errcap)
{
    mic *m = calloc(1, sizeof *m);
    if (!m) return NULL;
    m->c = *cfg;
    if (!m->c.rate) m->c.rate = 16000;
    if (!m->c.channels) m->c.channels = 1;
    if (!m->c.frame_ms) m->c.frame_ms = 20;
    if (!m->c.bitrate) m->c.bitrate = 24000;
    if (!m->c.payload_type) m->c.payload_type = 100;
    if (!m->c.rtp_clock) m->c.rtp_clock = m->c.rate;
    if (!m->c.src_rate) m->c.src_rate = m->c.rate;
    if (!m->c.src_channels) m->c.src_channels = m->c.channels;
    m->fpp = m->c.rate * m->c.frame_ms / 1000;
    if (m->c.channels > 2 || m->fpp == 0 || m->fpp > MIC_FRAME_MAX) { snprintf(err, errcap, "mic: bad format"); free(m); return NULL; }
    m->enc = codec_enc_open_opus(m->c.rate, m->c.channels, m->c.bitrate, 1, err, errcap);
    if (!m->enc) { free(m); return NULL; }
    resampler_init(&m->rs, m->c.src_rate, m->c.src_channels, m->c.rate, m->c.channels);
    rtp_put(m->hdr, 0, m->c.payload_type, m->c.seq0, m->c.ts0, m->c.ssrc);
    m->counter = m->c.counter0;
    m->emit = emit; m->ctx = ctx;
    return m;
}

static int send_frame(mic *m)
{
    uint8_t pkt[1500];
    int n = codec_enc_encode(m->enc, m->buf, m->fpp, pkt, AUDIO_MIC_MAX_PLAIN);
    uint32_t ts = rtp_ts(m->hdr);
    int r;
    if (n <= 0) { m->st.encode_errors++; return 0; }
    /* one Opus packet = one datagram: frame_bytes = the packet length. audio_mic_send advances the sequence number by one and the
       timestamp by one "frame" (n / frame_bytes = 1); the RTP timestamp of Opus counts samples, so it is set here afterwards. */
    r = audio_mic_send(m->c.key, m->hdr, pkt, (size_t)n, (size_t)n, &m->counter, m->emit, m->ctx);
    ts += (uint32_t)((uint64_t)m->fpp * m->c.rtp_clock / m->c.rate);
    m->hdr[4] = (uint8_t)(ts >> 24); m->hdr[5] = (uint8_t)(ts >> 16); m->hdr[6] = (uint8_t)(ts >> 8); m->hdr[7] = (uint8_t)ts;
    if (r == 1) { m->st.packets++; m->st.bytes += (uint64_t)n + AUDIO_RTP_HDR + AUDIO_TAIL; return 1; }
    m->st.send_errors++;
    return 0;
}

int mic_push(mic *m, const int16_t *pcm, size_t frames)
{
    int sent = 0;
    size_t chunk = 512, ch = m->c.channels;   /* 512 frames in -> at most 8x as many out (tmp holds 4096 per channel pair) */
    m->st.frames_in += frames;
    while (frames > 0) {
        size_t k = frames < chunk ? frames : chunk, n, i = 0;
        n = resampler_run(&m->rs, pcm, k, m->tmp, sizeof m->tmp / sizeof m->tmp[0] / ch);
        pcm += k * m->c.src_channels;
        frames -= k;
        while (i < n) {
            size_t take = m->fpp - m->have;
            if (take > n - i) take = n - i;
            memcpy(m->buf + m->have * ch, m->tmp + i * ch, take * ch * sizeof *m->tmp);
            m->have += take; i += take;
            if (m->have == m->fpp) { sent += send_frame(m); m->have = 0; }
        }
    }
    return sent;
}

const struct mic_stats *mic_get_stats(const mic *m) { return &m->st; }
int mic_lookahead(mic *m) { return codec_enc_lookahead(m->enc); }

void mic_close(mic *m)
{
    if (!m) return;
    codec_enc_close(m->enc);
    memset(m->c.key, 0, sizeof m->c.key);
    free(m);
}

struct source_wav { audio_source base; wav_reader r; char *path; int loop; };

static long swav_read(audio_source *s, int16_t *pcm, size_t frames)
{
    struct source_wav *w = (struct source_wav *)s;
    long n = wav_reader_get(&w->r, pcm, frames);
    if (n == 0 && w->loop) {
        wav_reader_close(&w->r);
        if (wav_reader_open(&w->r, w->path) != 0) return -1;
        n = wav_reader_get(&w->r, pcm, frames);
    }
    return n;
}
static void swav_close(audio_source *s)
{
    struct source_wav *w = (struct source_wav *)s;
    wav_reader_close(&w->r);
    free(w->path);
    free(w);
}

audio_source *source_wav_open(const char *path, int loop)
{
    struct source_wav *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->path = malloc(strlen(path) + 1);
    if (!w->path || wav_reader_open(&w->r, path) != 0) { free(w->path); free(w); return NULL; }
    strcpy(w->path, path);
    w->loop = loop;
    w->base.read = swav_read; w->base.close = swav_close;
    w->base.rate = w->r.rate; w->base.channels = w->r.channels;
    return &w->base;
}
