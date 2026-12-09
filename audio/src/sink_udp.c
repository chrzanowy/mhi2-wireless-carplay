/* SPDX-License-Identifier: GPL-3.0-or-later */
/* sink_pcm_udp (route A): PCM to the factory AirPlay receiver's audio socket as RTP packets of 16-bit big-endian interleaved PCM.
   Facts (stage5-hook-points.md 5.4): the stock receive buffer is 0x5c0 = 1472 bytes per datagram, RTP header 12 bytes included;
   352 frames per packet is the stock packet size; the format (rate/channels) is the one written into the stock SETUP.
   Pacing: packet k is sent when its last frame is due on the relay's output clock (anchor + (k + 1) * frames_per_packet / rate),
   so a packet never waits for data that is not there yet; a discontinuity of more than 100 ms (underrun, new stream) re-anchors
   the clock and sets the RTP marker bit. A partial packet at the end of a burst is padded with silence. */
#include "sink.h"
#include "resample.h"
#include "rtp.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

struct sink_udp {
    audio_sink base;
    struct sink_pcm_udp_cfg c;
    int fd;
    struct sockaddr_in to;
    resampler rs;
    int16_t *q;                /* ring of frames (c.channels interleaved) */
    size_t qcap, qhead, qlen;
    int16_t *tmp;
    size_t tmp_cap;
    int anchored, marker;
    int64_t anchor_us;
    uint64_t clock_frames;     /* frames sent since the anchor */
    uint16_t seq;
    uint32_t ts;
    struct sink_pcm_udp_stats st;
};

static int64_t pkt_due(const struct sink_udp *u)
{ return u->anchor_us + (int64_t)((u->clock_frames + u->c.frames_per_packet) * 1000000 / u->c.rate); }
static int64_t pkt_dur(const struct sink_udp *u) { return (int64_t)u->c.frames_per_packet * 1000000 / u->c.rate; }

static void send_packet(struct sink_udp *u)
{
    uint8_t d[SINK_UDP_MAX_DGRAM];
    size_t fpp = u->c.frames_per_packet, ch = u->c.channels, take = u->qlen < fpp ? u->qlen : fpp, i, k = AUDIO_RTP_HDR_LEN;
    rtp_put(d, u->marker, u->c.payload_type, u->seq, u->ts, u->c.ssrc);
    for (i = 0; i < take; i++) {
        const int16_t *f = u->q + ((u->qhead + i) % u->qcap) * ch;
        for (size_t c = 0; c < ch; c++, k += 2) { d[k] = (uint8_t)((uint16_t)f[c] >> 8); d[k + 1] = (uint8_t)f[c]; }
    }
    if (take < fpp) { memset(d + k, 0, (fpp - take) * ch * 2); k += (fpp - take) * ch * 2; u->st.padded++; }
    u->qhead = (u->qhead + take) % u->qcap;
    u->qlen -= take;
    if (sendto(u->fd, d, k, 0, (const struct sockaddr *)&u->to, sizeof u->to) == (ssize_t)k) { u->st.packets++; u->st.bytes += k; }
    else u->st.send_errors++;
    u->marker = 0;
    u->seq++;
    u->ts += (uint32_t)fpp;
    u->clock_frames += fpp;
}

static void udp_tick(audio_sink *s, int64_t now)
{
    struct sink_udp *u = (struct sink_udp *)s;
    if (!u->anchored) return;
    while (u->qlen >= u->c.frames_per_packet && now >= pkt_due(u)) send_packet(u);
    if (u->qlen > 0 && u->qlen < u->c.frames_per_packet && now >= pkt_due(u) + 2 * pkt_dur(u)) send_packet(u);
}

static int64_t udp_next(const audio_sink *s)
{
    const struct sink_udp *u = (const struct sink_udp *)s;
    if (!u->anchored || u->qlen == 0) return INT64_MAX;
    return u->qlen >= u->c.frames_per_packet ? pkt_due(u) : pkt_due(u) + 2 * pkt_dur(u);
}

static int udp_write(audio_sink *s, const int16_t *pcm, size_t frames, unsigned rate, unsigned ch, int64_t due)
{
    struct sink_udp *u = (struct sink_udp *)s;
    size_t n, need;
    const int16_t *src;
    if (rate != u->rs.in_rate || ch != u->rs.in_ch) resampler_init(&u->rs, rate, ch, u->c.rate, u->c.channels);
    if (u->anchored) {
        int64_t expect = u->anchor_us + (int64_t)((u->clock_frames + u->qlen) * 1000000 / u->c.rate);
        if (due - expect > 100000 || expect - due > 100000) {
            while (u->qlen > 0) send_packet(u);       /* the rest of the old burst, padded */
            u->anchored = 0;
            u->st.reanchors++;
        }
    }
    if (!u->anchored) { u->anchored = 1; u->anchor_us = due; u->clock_frames = 0; u->marker = 1; }
    if (resampler_is_identity(&u->rs)) { src = pcm; n = frames; }
    else {
        need = resampler_max_out(&u->rs, frames);
        if (need > u->tmp_cap) {
            int16_t *t = realloc(u->tmp, need * u->c.channels * sizeof *t);
            if (!t) return -1;
            u->tmp = t; u->tmp_cap = need;
        }
        n = resampler_run(&u->rs, pcm, frames, u->tmp, u->tmp_cap);
        src = u->tmp;
    }
    u->st.frames_in += n;
    for (size_t i = 0; i < n; i++) {
        if (u->qlen == u->qcap) {                       /* full: drop the oldest frame (the clock moves on with it) */
            u->qhead = (u->qhead + 1) % u->qcap; u->qlen--; u->st.frames_dropped++; u->clock_frames++;
        }
        memcpy(u->q + ((u->qhead + u->qlen) % u->qcap) * u->c.channels, src + i * u->c.channels, u->c.channels * sizeof *src);
        u->qlen++;
    }
    return 0;
}

static void udp_close(audio_sink *s)
{
    struct sink_udp *u = (struct sink_udp *)s;
    if (u->fd >= 0) close(u->fd);
    free(u->q);
    free(u->tmp);
    free(u);
}

static const struct audio_sink_ops udp_ops = { udp_write, udp_tick, udp_next, udp_close };

audio_sink *sink_pcm_udp_open(const struct sink_pcm_udp_cfg *cfg, char *err, size_t errcap)
{
    struct sink_udp *u;
    size_t maxf;
    if (!cfg->rate || !cfg->channels || cfg->channels > 2 || !cfg->port || cfg->port > 65535 || !cfg->host) {
        snprintf(err, errcap, "sink_pcm_udp: bad format or port"); return NULL;
    }
    u = calloc(1, sizeof *u);
    if (!u) return NULL;
    u->c = *cfg;
    maxf = (SINK_UDP_MAX_DGRAM - AUDIO_RTP_HDR_LEN) / (2u * cfg->channels);
    if (!u->c.frames_per_packet) u->c.frames_per_packet = 352;
    if (u->c.frames_per_packet > maxf) u->c.frames_per_packet = (unsigned)maxf;
    if (!u->c.payload_type) u->c.payload_type = 96;
    if (!u->c.max_queue_ms) u->c.max_queue_ms = 2000;
    u->qcap = (size_t)u->c.rate * u->c.max_queue_ms / 1000;
    if (u->qcap < 4u * u->c.frames_per_packet) u->qcap = 4u * u->c.frames_per_packet;
    u->q = malloc(u->qcap * u->c.channels * sizeof *u->q);
    u->fd = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&u->to, 0, sizeof u->to);
    u->to.sin_family = AF_INET;
    u->to.sin_port = htons((uint16_t)cfg->port);
    if (!u->q || u->fd < 0 || inet_pton(AF_INET, cfg->host, &u->to.sin_addr) != 1) {
        snprintf(err, errcap, "sink_pcm_udp: socket or address failed");
        udp_close(&u->base); return NULL;
    }
    fcntl(u->fd, F_SETFL, fcntl(u->fd, F_GETFL) | O_NONBLOCK);
    resampler_init(&u->rs, u->c.rate, u->c.channels, u->c.rate, u->c.channels);
    u->seq = cfg->seq0; u->ts = cfg->ts0;
    u->base.ops = &udp_ops;
    return &u->base;
}

const struct sink_pcm_udp_stats *sink_pcm_udp_stats(const audio_sink *s) { return &((const struct sink_udp *)s)->st; }
