/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Jitter buffer of one audio stream: packets ordered by RTP sequence number, played out by a clock derived from the RTP timestamps:
       due(ts) = t0 + (ts - base_ts) / rtp_clock,  t0 = arrival of the first packet + latency.
   Fixed mode (media, stream 102): constant latency (default 1000 ms, the audioLatencyMs the phone negotiates for media).
   Adaptive mode (speech, telephony): a small target latency that grows by one packet after each late packet (a concealed frame is
   inserted) and shrinks by one packet after a quiet period (one packet is dropped), between min and max. It also grows by one
   packet when the buffer ran dry and the next packet follows with no timestamp gap (starved: late, not a pause of the phone).
   A packet missing at its due time while later packets wait is reported LOST (the caller conceals it); missing with nothing
   buffered is an underrun: the clock stops and the next packet starts it again with the full latency. Sequence jumps beyond the
   buffer or timestamp jumps beyond one second re-anchor the clock (resync). Not thread safe; one owner. */
#ifndef AUDIO_JITTER_H
#define AUDIO_JITTER_H
#include <stddef.h> /* before <stdint.h>: the QNX 6.5 headers need this order */
#include <stdint.h>

struct jb_cfg {
    unsigned rtp_clock;        /* Hz of the RTP timestamps */
    unsigned frame_ts;         /* expected timestamp step per packet (1024 AAC; Opus 20 ms: rtp_clock / 50) */
    unsigned latency_ms;       /* fixed: the playout delay; adaptive: the start target */
    int adaptive;
    unsigned min_ms, max_ms;   /* adaptive bounds (0 = one packet / 300 ms) */
    unsigned quiet_ms;         /* adaptive: shrink after this long without a late packet (0 = 10000) */
    unsigned slots;            /* 0 = derived from the latency */
    size_t max_payload;        /* bytes per packet (0 = 1500) */
    unsigned servo_max_ppm;    /* fixed mode only: rate servo (visit 6 live drive, 2026-12-04). The play-out clock is slewed by up to +-this
                                  many ppm to hold the target depth (PI controller on the smoothed buffered-ahead time; > 0 = play
                                  slower), the applied value is in jb_out.ppm for the caller to stretch the PCM the same way, and a
                                  packet whose timestamp jumps less than a second against its predecessor is spliced (played right
                                  after it, no gap). 0 = off: the clock and the output are exactly as without it */
};

enum { JB_NONE = 0, JB_PACKET, JB_LOST, JB_INSERT, JB_DROP };
enum { JB_PUT_OK = 0, JB_PUT_DUP, JB_PUT_LATE, JB_PUT_TOOBIG, JB_PUT_RESYNC };

struct jb_out {
    int kind;                  /* JB_PACKET: play data; JB_LOST: conceal (next = the following packet if buffered, for FEC);
                                  JB_INSERT: conceal one extra frame (latency grows); JB_DROP: decode data but discard the output */
    uint16_t seq;
    uint32_t ts;
    const uint8_t *data;       /* valid until the next jb_put or jb_get */
    size_t len;
    const uint8_t *next;
    size_t next_len;
    int64_t due_us;
    int ppm;                   /* servo: the rate correction in force for this frame (also for concealed frames); 0 = none */
};

struct jb_stats {
    uint64_t received, duplicates, late, lost, reordered, resyncs, underruns, too_big, adapt_up, adapt_down;
    uint64_t starved;          /* underruns where the next packet came with no timestamp gap (late, not a pause): target grown */
    /* timestamp discontinuities (visit 6 live drive, 2026-12-04): a packet accepted although its timestamp is more than one frame
       away from where its sequence number puts it (tsjump), and every such packet or resync is one event; the last event is kept
       for the caller to log (the buffer itself never logs) */
    uint64_t tsjump;
    int64_t tsjump_max_us;     /* largest absolute deviation of an accepted packet, microseconds */
    uint64_t events;           /* tsjump + resyncs: a caller that saw the count change reads the ev_* fields */
    int ev_resync;             /* the last event was a resync (1), an accepted jump (0) or a spliced jump (2) */
    uint16_t ev_seq;
    uint32_t ev_exp_ts, ev_got_ts;
    int64_t ev_dev_us;         /* got - expected, signed, microseconds */
    unsigned ev_depth;         /* packets buffered when it happened */
    uint64_t splices;          /* servo: packets played right after their predecessor although their timestamp jumped (counted in events) */
    int servo_ppm, servo_ppm_min, servo_ppm_max;   /* the correction now, and the extremes since the stream opened */
};

typedef struct jb jb;
jb      *jb_open(const struct jb_cfg *cfg);
int      jb_put(jb *j, uint16_t seq, uint32_t ts, const uint8_t *p, size_t n, int64_t now_us);   /* JB_PUT_* */
int      jb_get(jb *j, int64_t now_us, struct jb_out *o);                                         /* JB_NONE when nothing is due */
int64_t  jb_next_due(const jb *j);                                                                /* INT64_MAX: nothing scheduled */
unsigned jb_target_ms(const jb *j);
unsigned jb_depth(const jb *j);                                                                   /* packets buffered */
const struct jb_stats *jb_get_stats(const jb *j);
void     jb_reset(jb *j);
void     jb_close(jb *j);
#endif
