/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Audio relay of one wireless CarPlay stream: the phone's encrypted datagrams
       [RTP header 12, clear][ChaCha20-Poly1305 ciphertext][tag 16][nonce counter 8, little endian]   (pairing/src/audio.h)
   are opened with the stream key, checked (RTP version, anti-replay on the authenticated nonce counter, the RTP sequence number
   against that counter; then duplicates, reorder, late, gaps), held in a jitter buffer,
   decoded (AAC-LC or Opus) at their due time and handed to a sink. The caller fills relay_cfg from the stream's SETUP and owns
   the socket: it passes every received datagram to relay_input() and calls relay_tick() when relay_next_due() has come.
   Keys are only copied into the relay state; nothing here logs.
   Replay protection: the RTP header bytes 0..3 (and so the sequence number) are not authenticated, the nonce counter in the tail
   is (it is the nonce). A window of AUDIO_REPLAY_WINDOW counters drops a packet whose counter was seen (replayed) or lies below
   the window (replay_old), whatever its sequence number says. The jitter buffer keeps ordering by the RTP sequence number (its
   loss / reorder logic and the stats stay the phone's), but the number must agree with the counter: the phone raises both by one
   per packet, so seq - counter (mod 2^16) is fixed for a stream. It is learned from the first authenticated packet; a packet
   with another offset is dropped (seq_mismatch), so an altered seq on a fresh or replayed packet cannot reorder or resync the
   buffer (strict_seq; by default such a packet is only counted, see relay_cfg). Should a real phone restart one of the two
   mid-stream, RELAY_SEQ_RELEARN authenticated, new packets in a row with one
   common new offset make it the stream's offset (a few packets are lost once; a replayer cannot produce new counters). */
#ifndef AUDIO_RELAY_H
#define AUDIO_RELAY_H
#include <stddef.h> /* before <stdint.h>: the QNX 6.5 headers need this order */
#include <stdint.h>
#include "codec.h"
#include "sink.h"

#define RELAY_MAX_DGRAM 2048   /* anything longer is malformed (the Wi-Fi MTU allows 1472 bytes of UDP payload) */

struct relay_cfg {
    unsigned stream_type;      /* 100/101/102 (SETUP "type"), informative */
    uint8_t key[32];           /* DataStream output key of this stream (what the phone seals with) */
    int codec;                 /* AUDIO_CODEC_AAC_LC (media, 102), AUDIO_CODEC_OPUS (speech, Siri, telephony) or AUDIO_CODEC_PCM */
    unsigned rate, channels;   /* stream format (AAC-LC: 48000/2; Opus: 16000, 24000 or 48000 / 1) */
    unsigned spf;              /* frames per packet (SETUP spf/framesPerPacket); 0 = 1024 AAC, rate/50 Opus */
    unsigned rtp_clock;        /* Hz of the RTP timestamps; 0 = rate (LIVI forces 48000 for Opus: set it here if the phone does) */
    uint8_t asc[16];           /* AAC: AudioSpecificConfig; asc_len 0 = built from rate/channels (0x11 0x90 for 48 kHz stereo) */
    size_t asc_len;
    int aac_backend;           /* AAC_BACKEND_* */
    unsigned out_rate;         /* Opus: decode at this rate (the sink's rate when Opus supports it); 0 = rate */
    unsigned latency_ms;       /* 0 = 1000 for AAC (media), 60 for Opus */
    int adaptive;              /* -1 = by codec (Opus adaptive, AAC fixed), 0 fixed, 1 adaptive */
    unsigned min_latency_ms, max_latency_ms;  /* adaptive bounds; 0 = 40 / 300 */
    unsigned servo_max_ppm;    /* fixed-latency streams (media): rate servo, up to +-this many ppm of play-out clock and PCM length
                                  correction to hold the jitter target (jitter.h); 0 = off, exactly as before; ignored when adaptive */
    int strict_seq;            /* 1: drop a packet whose RTP seq does not follow the counter (the rule above); 0 (default, until
                                  checked against a real phone in the car): only count it in seq_mismatch and follow the new
                                  offset, the packet goes on; the anti-replay window applies either way */
};

struct relay_stats {
    uint64_t packets, bytes;   /* datagrams handed in */
    uint64_t malformed;        /* too short, too long, not RTP version 2, CSRC/extension, empty payload */
    uint64_t decrypt_fail;     /* tag check failed (wrong key, corrupted) */
    uint64_t duplicates, late, lost, reordered, resyncs, underruns, starved;
    uint64_t concealed;        /* frames-of-packets produced by concealment (one per lost packet or inserted frame) */
    uint64_t decode_errors;    /* packets the decoder refused (concealed instead) */
    uint64_t frames_out;       /* PCM frames handed to the sink */
    uint64_t sink_errors;
    uint64_t replayed;         /* authenticated counter seen before (a replay or a network duplicate): dropped */
    uint64_t replay_old;       /* counter below the anti-replay window: dropped */
    uint64_t seq_mismatch;     /* RTP sequence number not consistent with the counter: dropped (strict_seq) or only counted */
    /* jitter buffer timestamp discontinuities (jitter.h jb_stats): accepted jumps, the largest, and the last event */
    uint64_t tsjump, events;
    int64_t tsjump_max_us, ev_dev_us;
    int ev_resync;
    uint16_t ev_seq;
    uint32_t ev_exp_ts, ev_got_ts;
    unsigned ev_depth;
    uint64_t splices;          /* servo: timestamp jumps played through without a gap */
    int servo_ppm, servo_ppm_min, servo_ppm_max;
};
#define RELAY_SEQ_RELEARN 8

typedef struct relay relay;
relay   *relay_open(const struct relay_cfg *cfg, audio_sink *sink, char *err, size_t errcap);   /* sink stays the caller's */
void     relay_input(relay *r, const uint8_t *dgram, size_t n, int64_t now_us);
void     relay_tick(relay *r, int64_t now_us);
int64_t  relay_next_due(const relay *r);       /* INT64_MAX: nothing scheduled */
const struct relay_stats *relay_get_stats(relay *r);
const char *relay_backend(const relay *r);
unsigned relay_out_rate(const relay *r);
unsigned relay_out_channels(const relay *r);
unsigned relay_latency_ms(const relay *r);
unsigned relay_depth(const relay *r);           /* packets waiting in the jitter buffer */
void     relay_close(relay *r);
#endif
