/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "relay.h"
#include "audio.h"
#include "jitter.h"
#include "rtp.h"
#include "stretch.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct relay {
    struct relay_cfg c;
    codec_dec *dec;
    jb *jb;
    audio_sink *sink;
    struct relay_stats st;
    struct audio_replay rw;     /* anti-replay window of the nonce counter */
    int seq_known;              /* seq_off learned */
    uint16_t seq_off;           /* RTP seq - counter (mod 2^16) of this stream */
    uint16_t cand_off;          /* relearn: candidate offset and how many new packets in a row agreed on it */
    unsigned cand_n;
    uint8_t plain[RELAY_MAX_DGRAM];
    int16_t pcm[CODEC_MAX_FRAMES * CODEC_MAX_CH];
    stretcher sx;               /* servo: the PCM stretched by the jitter buffer's correction */
    int servo;
    int16_t spcm[(CODEC_MAX_FRAMES + CODEC_MAX_FRAMES / 40 + 8) * CODEC_MAX_CH];
};

relay *relay_open(const struct relay_cfg *cfg, audio_sink *sink, char *err, size_t errcap)
{
    relay *r;
    struct codec_dec_cfg dc;
    struct jb_cfg jc;
    if (!sink) { snprintf(err, errcap, "relay: no sink"); return NULL; }
    r = calloc(1, sizeof *r);
    if (!r) { snprintf(err, errcap, "relay: out of memory"); return NULL; }
    r->c = *cfg;
    r->sink = sink;
    if (r->c.codec == AUDIO_CODEC_AAC_LC) {
        if (!r->c.rate) r->c.rate = 48000;
        if (!r->c.channels) r->c.channels = 2;
        if (!r->c.spf) r->c.spf = 1024;
        if (!r->c.latency_ms) r->c.latency_ms = 1000;
        if (r->c.adaptive < 0) r->c.adaptive = 0;
    } else {
        if (!r->c.rate) r->c.rate = 16000;
        if (!r->c.channels) r->c.channels = 1;
        if (!r->c.spf) r->c.spf = r->c.rate / 50;
        if (!r->c.latency_ms) r->c.latency_ms = 60;
        if (r->c.adaptive < 0) r->c.adaptive = 1;
    }
    if (!r->c.rtp_clock) r->c.rtp_clock = r->c.rate;
    memset(&dc, 0, sizeof dc);
    dc.codec = r->c.codec; dc.rate = r->c.rate; dc.channels = r->c.channels; dc.out_rate = r->c.out_rate;
    dc.asc = r->c.asc_len ? r->c.asc : NULL; dc.asc_len = r->c.asc_len; dc.aac_backend = r->c.aac_backend;
    r->dec = codec_dec_open(&dc, err, errcap);
    memset(&jc, 0, sizeof jc);
    jc.rtp_clock = r->c.rtp_clock;
    jc.frame_ts = (unsigned)((uint64_t)r->c.spf * r->c.rtp_clock / r->c.rate);
    jc.latency_ms = r->c.latency_ms;
    jc.adaptive = r->c.adaptive;
    jc.min_ms = r->c.min_latency_ms ? r->c.min_latency_ms : 40;
    jc.max_ms = r->c.max_latency_ms ? r->c.max_latency_ms : 300;
    jc.max_payload = RELAY_MAX_DGRAM - AUDIO_RTP_HDR - AUDIO_TAIL;
    if (!r->c.adaptive && r->c.servo_max_ppm && r->c.channels <= 2) {
        jc.servo_max_ppm = r->c.servo_max_ppm > 10000 ? 10000 : r->c.servo_max_ppm;
        r->servo = 1;
    }
    if (r->dec) r->jb = jb_open(&jc);
    if (r->servo && r->dec) stretch_init(&r->sx, codec_dec_channels(r->dec));
    if (!r->dec || !r->jb) {
        if (r->dec && !r->jb) snprintf(err, errcap, "relay: jitter buffer");
        relay_close(r);
        return NULL;
    }
    return r;
}

void relay_input(relay *r, const uint8_t *d, size_t n, int64_t now)
{
    size_t len = 0;
    uint64_t ctr;
    uint16_t off;
    int e;
    r->st.packets++;
    r->st.bytes += n;
    if (n > RELAY_MAX_DGRAM || n < AUDIO_RTP_HDR + AUDIO_TAIL + 1) { r->st.malformed++; return; }
    /* header checks before the tag: the header is authenticated only in part (AAD = bytes 4..11) */
    if (rtp_version(d) != 2 || (d[0] & 0x1f) != 0) { r->st.malformed++; return; }
    audio_pkt_counter(d, n, &ctr);
    e = audio_replay_check(&r->rw, ctr);   /* before the decryption: a replay costs no AEAD; a forged counter fails the tag below */
    if (e == AUDIO_E_REPLAY) { r->st.replayed++; return; }
    if (e == AUDIO_E_OLD) { r->st.replay_old++; return; }
    e = audio_pkt_open(r->c.key, d, n, r->plain, sizeof r->plain, &len);
    if (e == AUDIO_E_TAG) { r->st.decrypt_fail++; return; }
    if (e != AUDIO_OK || len <= AUDIO_RTP_HDR) { r->st.malformed++; return; }
    audio_replay_mark(&r->rw, ctr);         /* authenticated: the counter is used up, whatever happens to the packet now */
    off = (uint16_t)(rtp_seq(r->plain) - (uint16_t)ctr);
    if (!r->seq_known) { r->seq_off = off; r->seq_known = 1; }
    if (off != r->seq_off && !r->c.strict_seq) {
        r->st.seq_mismatch++;               /* lenient (default): counted, followed, the packet goes on */
        r->seq_off = off;
    } else if (off != r->seq_off) {
        if (r->cand_n && off == r->cand_off) r->cand_n++;
        else { r->cand_off = off; r->cand_n = 1; }
        if (r->cand_n < RELAY_SEQ_RELEARN) { r->st.seq_mismatch++; return; }
        r->seq_off = off;                   /* the phone restarted one of the two: follow it */
    }
    r->cand_n = 0;
    switch (jb_put(r->jb, rtp_seq(r->plain), rtp_ts(r->plain), r->plain + AUDIO_RTP_HDR, len - AUDIO_RTP_HDR, now)) {
    case JB_PUT_TOOBIG: r->st.malformed++; break;
    default: break;
    }
}

static void emit(relay *r, int frames, int64_t due, int ppm)
{
    if (frames <= 0) return;
    if (r->servo) {   /* the correction the jitter buffer put on the clock goes on the PCM too: a stream played slower is longer */
        size_t cap = (size_t)frames + (size_t)frames / 40 + 8;
        frames = (int)stretch_run(&r->sx, ppm, r->pcm, (size_t)frames, r->spcm, cap);
        if (frames <= 0) return;
        if (sink_write(r->sink, r->spcm, (size_t)frames, codec_dec_rate(r->dec), codec_dec_channels(r->dec), due) != 0) r->st.sink_errors++;
        r->st.frames_out += (uint64_t)frames;
        return;
    }
    if (sink_write(r->sink, r->pcm, (size_t)frames, codec_dec_rate(r->dec), codec_dec_channels(r->dec), due) != 0) r->st.sink_errors++;
    r->st.frames_out += (uint64_t)frames;
}

void relay_tick(relay *r, int64_t now)
{
    struct jb_out o;
    const size_t cap = CODEC_MAX_FRAMES;
    for (;;) {
        int k = jb_get(r->jb, now, &o), f;
        if (k == JB_NONE) break;
        switch (k) {
        case JB_PACKET:
        case JB_DROP:
            f = codec_dec_decode(r->dec, o.data, o.len, r->pcm, cap);
            if (f < 0) { r->st.decode_errors++; f = codec_dec_conceal(r->dec, NULL, 0, r->pcm, cap); r->st.concealed++; }
            if (k == JB_PACKET) emit(r, f, o.due_us, o.ppm);
            break;
        case JB_LOST:
        case JB_INSERT:
            f = codec_dec_conceal(r->dec, o.next, o.next_len, r->pcm, cap);
            r->st.concealed++;
            emit(r, f, o.due_us, o.ppm);
            break;
        default: break;
        }
    }
    sink_tick(r->sink, now);
}

int64_t relay_next_due(const relay *r)
{
    int64_t a = jb_next_due(r->jb), b = sink_next_due(r->sink);
    return a < b ? a : b;
}

const struct relay_stats *relay_get_stats(relay *r)
{
    const struct jb_stats *j = jb_get_stats(r->jb);
    r->st.duplicates = j->duplicates; r->st.late = j->late; r->st.lost = j->lost; r->st.reordered = j->reordered;
    r->st.resyncs = j->resyncs; r->st.underruns = j->underruns; r->st.starved = j->starved;
    r->st.tsjump = j->tsjump; r->st.tsjump_max_us = j->tsjump_max_us; r->st.events = j->events;
    r->st.ev_resync = j->ev_resync; r->st.ev_seq = j->ev_seq; r->st.ev_exp_ts = j->ev_exp_ts; r->st.ev_got_ts = j->ev_got_ts;
    r->st.ev_dev_us = j->ev_dev_us; r->st.ev_depth = j->ev_depth;
    r->st.splices = j->splices; r->st.servo_ppm = j->servo_ppm; r->st.servo_ppm_min = j->servo_ppm_min; r->st.servo_ppm_max = j->servo_ppm_max;
    return &r->st;
}

const char *relay_backend(const relay *r) { return codec_dec_backend(r->dec); }
unsigned relay_out_rate(const relay *r) { return codec_dec_rate(r->dec); }
unsigned relay_out_channels(const relay *r) { return codec_dec_channels(r->dec); }
unsigned relay_latency_ms(const relay *r) { return jb_target_ms(r->jb); }
unsigned relay_depth(const relay *r) { return jb_depth(r->jb); }

void relay_close(relay *r)
{
    if (!r) return;
    codec_dec_close(r->dec);
    jb_close(r->jb);
    memset(r->c.key, 0, sizeof r->c.key);
    free(r);
}
