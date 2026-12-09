/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "jitter.h"
#include <stdlib.h>
#include <string.h>

struct slot { int used; uint16_t seq; uint32_t ts; size_t len; uint8_t *data; };

enum { ST_EMPTY = 0, ST_PLAYING, ST_IDLE };

struct jb {
    struct jb_cfg c;
    struct slot *s;
    unsigned n;                /* slots, power of two */
    uint8_t *pool;
    int state;
    uint16_t next_seq, highest;
    uint32_t next_ts, base_ts, frame_ts;
    int64_t t0;
    unsigned count;
    uint64_t hist;             /* bit k: next_seq - 1 - k was played from a real packet */
    unsigned target_ms;
    int64_t last_late, last_adapt;
    uint32_t idle_ts;          /* next_ts when the buffer ran dry (ST_IDLE) */
    unsigned pending_insert, pending_drop;
    struct jb_stats st;
    /* servo (servo_max_ppm > 0) */
    double ema_ms, integ_ppm;  /* smoothed buffer error (ms), integral part of the correction (ppm) */
    int ema_init;
    int64_t slew_ns;           /* correction not yet moved into t0 (below one microsecond) */
    uint32_t high_ts, last_ts; /* timestamp of the highest sequence number queued; of the packet played last */
    int64_t last_due;          /* when that one was due (after any splice) */
    uint16_t spliced_seq;
    int spliced_valid;
};

/* Servo constants (visit 6 live drive, 2026-12-04; tuned on a loop model of the 0.18 % drain: P 25 ppm per ms of smoothed error gives a
   crossover near 0.025 rad/s, the smoothing (12 s) adds under 20 degrees of lag, the integral (200 s) takes over the phone's steady
   rate offset without a standing error and keeps 40+ degrees of phase margin. Smoothing at ~10 s so one Wi-Fi hiccup (a burst of
   100 ms) moves the correction by under 25 ppm. */
#define SERVO_KP 25.0
#define SERVO_TI_S 200.0
#define SERVO_TAU_S 12.0

static int64_t frame_us(const jb *j) { return (int64_t)j->frame_ts * 1000000 / j->c.rtp_clock; }
static int64_t due_of(const jb *j, uint32_t ts) { return j->t0 + (int64_t)(int32_t)(ts - j->base_ts) * 1000000 / j->c.rtp_clock; }

jb *jb_open(const struct jb_cfg *cfg)
{
    jb *j;
    unsigned frames, n = 16, fms;
    if (!cfg->rtp_clock || !cfg->frame_ts) return NULL;
    j = calloc(1, sizeof *j);
    if (!j) return NULL;
    j->c = *cfg;
    if (!j->c.max_payload) j->c.max_payload = 1500;
    fms = (unsigned)((uint64_t)cfg->frame_ts * 1000 / cfg->rtp_clock);
    if (!fms) fms = 1;
    if (!j->c.max_ms) j->c.max_ms = 300;
    if (!j->c.min_ms) j->c.min_ms = fms;
    if (!j->c.quiet_ms) j->c.quiet_ms = 10000;
    if (j->c.adaptive) {
        if (j->c.max_ms < j->c.min_ms) j->c.max_ms = j->c.min_ms;
        if (j->c.latency_ms < j->c.min_ms) j->c.latency_ms = j->c.min_ms;
        if (j->c.latency_ms > j->c.max_ms) j->c.latency_ms = j->c.max_ms;
    }
    frames = (j->c.adaptive ? j->c.max_ms : j->c.latency_ms) / fms + 1;
    if (cfg->slots) frames = cfg->slots / 2;
    while (n < 2 * frames + 16 && n < 1024) n <<= 1;
    j->n = n;
    j->s = calloc(n, sizeof *j->s);
    j->pool = malloc(n * j->c.max_payload);
    if (!j->s || !j->pool) { jb_close(j); return NULL; }
    for (unsigned i = 0; i < n; i++) j->s[i].data = j->pool + i * j->c.max_payload;
    j->frame_ts = cfg->frame_ts;
    j->target_ms = j->c.latency_ms;
    return j;
}

void jb_reset(jb *j)
{
    for (unsigned i = 0; i < j->n; i++) j->s[i].used = 0;
    j->count = 0;
    j->state = ST_EMPTY;
    j->hist = 0;
    j->pending_insert = j->pending_drop = 0;
}

static void anchor(jb *j, uint16_t seq, uint32_t ts, int64_t now)
{
    j->t0 = now + (int64_t)j->target_ms * 1000;
    j->base_ts = ts;
    j->next_seq = j->highest = seq;
    j->next_ts = ts;
    j->hist = 0;
    j->state = ST_PLAYING;
    j->pending_insert = j->pending_drop = 0;
    j->last_late = j->last_adapt = now;
    j->high_ts = ts;
    j->ema_init = 0;           /* the integral part stays: the phone's rate offset is the same after a restart */
    j->slew_ns = 0;
    j->spliced_valid = 0;
    j->st.servo_ppm = 0;
}

static void store(jb *j, uint16_t seq, uint32_t ts, const uint8_t *p, size_t n)
{
    struct slot *s = &j->s[seq & (j->n - 1)];
    if (!s->used) j->count++;
    s->used = 1; s->seq = seq; s->ts = ts; s->len = n;
    memcpy(s->data, p, n);
}

static void on_late(jb *j, int64_t now)
{
    j->last_late = now;
    if (j->c.adaptive && j->target_ms < j->c.max_ms) {
        unsigned step = (unsigned)(frame_us(j) / 1000);
        if (j->target_ms + step <= j->c.max_ms) { j->target_ms += step; j->pending_insert++; }
    }
}

/* adaptive: the buffer ran dry and the next packet continues the stream with no gap in its timestamp, so the phone did not pause
   (a pause moves the timestamp on by its length): the packet was only late. Grow the target by one packet, like a late packet,
   but no inserted frame is needed: the restart (anchor) waits the new target anyway. */
static void on_starved(jb *j, uint32_t ts, int64_t now)
{
    int32_t gap = (int32_t)(ts - j->idle_ts);
    unsigned step;
    if (!j->c.adaptive || gap < 0 || gap > 2 * (int32_t)j->frame_ts) return;
    j->st.starved++;
    j->last_late = now;
    step = (unsigned)(frame_us(j) / 1000);
    if (j->target_ms + step <= j->c.max_ms) { j->target_ms += step; j->st.adapt_up++; }
}

static void note_event(jb *j, int resync, uint16_t seq, uint32_t ts, uint32_t exp_ts, int64_t dev_us)
{
    j->st.events++;
    j->st.ev_resync = resync;
    j->st.ev_seq = seq;
    j->st.ev_exp_ts = exp_ts;
    j->st.ev_got_ts = ts;
    j->st.ev_dev_us = dev_us;
    j->st.ev_depth = j->count;
}

int jb_put(jb *j, uint16_t seq, uint32_t ts, const uint8_t *p, size_t n, int64_t now)
{
    int d;
    if (n > j->c.max_payload) { j->st.too_big++; return JB_PUT_TOOBIG; }
    j->st.received++;
    if (j->state == ST_IDLE) {
        d = (int16_t)(uint16_t)(seq - j->next_seq);
        if (d < 0 && d > -(int)j->n) {
            if (d >= -64 && (j->hist >> (-d - 1) & 1)) { j->st.duplicates++; return JB_PUT_DUP; }
            j->st.late++; on_late(j, now); return JB_PUT_LATE;
        }
        if (d > 0 && d < (int)j->n) j->st.lost += (uint64_t)d;   /* skipped while idle: never concealed */
        if (d == 0) on_starved(j, ts, now);
        jb_reset(j);
    }
    if (j->state == ST_EMPTY) { anchor(j, seq, ts, now); store(j, seq, ts, p, n); return JB_PUT_OK; }
    d = (int16_t)(uint16_t)(seq - j->next_seq);
    if (d < 0) {
        if (d >= -64 && (j->hist >> (-d - 1) & 1)) { j->st.duplicates++; return JB_PUT_DUP; }
        if (d >= -2 * (int)j->n) { j->st.late++; on_late(j, now); return JB_PUT_LATE; }
    } else if (d < (int)j->n) {
        /* timestamp sanity: more than one second away from where the sequence number puts it -> the phone restarted the stream */
        int64_t expect = due_of(j, j->next_ts) + (int64_t)d * frame_us(j), got = due_of(j, ts);
        if (got - expect <= 1000000 && expect - got <= 1000000) {
            struct slot *s = &j->s[seq & (j->n - 1)];
            int64_t dticks = (int32_t)(ts - (j->next_ts + (uint32_t)d * j->frame_ts));   /* exact, no rounding of microseconds */
            int64_t dev = dticks * 1000000 / (int64_t)j->c.rtp_clock, adev = dev < 0 ? -dev : dev;
            if (s->used && s->seq == seq) { j->st.duplicates++; return JB_PUT_DUP; }
            if (dticks > (int64_t)j->frame_ts || -dticks > (int64_t)j->frame_ts) {   /* accepted, but not where its sequence number puts it: we would play silence or skip */
                j->st.tsjump++;
                if (adev > j->st.tsjump_max_us) j->st.tsjump_max_us = adev;
                note_event(j, 0, seq, ts, j->next_ts + (uint32_t)d * j->frame_ts, dev);
            }
            store(j, seq, ts, p, n);
            if ((int16_t)(uint16_t)(seq - j->highest) < 0) j->st.reordered++;
            else { j->highest = seq; j->high_ts = ts; }
            return JB_PUT_OK;
        }
    }
    j->st.resyncs++;
    {
        int64_t dev = due_of(j, ts) - (due_of(j, j->next_ts) + (int64_t)d * frame_us(j));
        note_event(j, 1, seq, ts, j->next_ts + (uint32_t)d * j->frame_ts, dev);
    }
    jb_reset(j);
    anchor(j, seq, ts, now);
    store(j, seq, ts, p, n);
    return JB_PUT_RESYNC;
}

static struct slot *at(jb *j, uint16_t seq)
{
    struct slot *s = &j->s[seq & (j->n - 1)];
    return s->used && s->seq == seq ? s : NULL;
}

int64_t jb_next_due(const jb *j)
{
    const struct slot *s;
    if (j->state != ST_PLAYING) return INT64_MAX;
    s = &j->s[j->next_seq & (j->n - 1)];
    if (!j->pending_insert && s->used && s->seq == j->next_seq) return due_of(j, s->ts);
    return due_of(j, j->next_ts);
}

/* One controller step per played packet: the buffered-ahead time of the newest queued packet against the target, smoothed, then
   PI. Positive correction = play slower (the buffer is below its target). */
static void servo_step(jb *j, int64_t now)
{
    double dt = (double)frame_us(j) / 1e6, lim = (double)j->c.servo_max_ppm;
    double err = ((double)(due_of(j, j->high_ts) - now) + (double)frame_us(j) / 2.0 - (double)j->target_ms * 1000.0) / 1000.0;
    double ppm;
    if (!j->ema_init) { j->ema_ms = err; j->ema_init = 1; }
    else j->ema_ms += (err - j->ema_ms) * dt / SERVO_TAU_S;
    j->integ_ppm -= j->ema_ms * dt * SERVO_KP / SERVO_TI_S;
    if (j->integ_ppm > lim) j->integ_ppm = lim;
    if (j->integ_ppm < -lim) j->integ_ppm = -lim;
    ppm = -SERVO_KP * j->ema_ms + j->integ_ppm;
    if (ppm > lim) ppm = lim;
    if (ppm < -lim) ppm = -lim;
    j->st.servo_ppm = (int)(ppm < 0 ? ppm - 0.5 : ppm + 0.5);
    if (j->st.servo_ppm < j->st.servo_ppm_min) j->st.servo_ppm_min = j->st.servo_ppm;
    if (j->st.servo_ppm > j->st.servo_ppm_max) j->st.servo_ppm_max = j->st.servo_ppm;
}

/* One frame of play-out time passes at the current correction: the clock moves by frame * ppm / 1e6, kept to the nanosecond. */
static void servo_slew(jb *j)
{
    int64_t ns;
    if (!j->c.servo_max_ppm) return;
    j->slew_ns += (int64_t)j->frame_ts * 1000000000 / j->c.rtp_clock * j->st.servo_ppm / 1000000;
    ns = j->slew_ns / 1000;
    j->t0 += ns;
    j->slew_ns -= ns * 1000;
}

/* Splice: the packet about to be played follows a packet played from real data, but its timestamp is not the next one (more than a
   frame off, less than a second): it is played right after its predecessor, no gap and no waiting out the jump. Done here, at play
   time, so packets queued before it keep their schedule. */
static void splice(jb *j, const struct slot *s)
{
    int32_t dev = (int32_t)(s->ts - (j->last_ts + j->c.frame_ts)), lim = (int32_t)j->c.frame_ts;
    int64_t want, have;
    if (dev <= lim && dev >= -lim) return;
    if ((int64_t)(dev < 0 ? -(int64_t)dev : dev) * 1000000 >= (int64_t)j->c.rtp_clock * 1000000) return;   /* a second or more: resync */
    want = j->last_due + frame_us(j);
    have = due_of(j, s->ts);
    if (want == have) return;
    j->t0 += want - have;
    if (!j->spliced_valid || j->spliced_seq != s->seq) {
        j->spliced_valid = 1;
        j->spliced_seq = s->seq;
        j->st.splices++;
        note_event(j, 2, s->seq, s->ts, j->last_ts + j->c.frame_ts, (int64_t)dev * 1000000 / (int64_t)j->c.rtp_clock);
    }
}

int jb_get(jb *j, int64_t now, struct jb_out *o)
{
    struct slot *s, *nx;
    int64_t due;
    memset(o, 0, sizeof *o);
    if (j->state != ST_PLAYING) return JB_NONE;
    if (j->c.adaptive && !j->pending_drop && j->target_ms > j->c.min_ms && now - j->last_late >= (int64_t)j->c.quiet_ms * 1000
        && now - j->last_adapt >= (int64_t)j->c.quiet_ms * 1000) {
        unsigned step = (unsigned)(frame_us(j) / 1000);
        if (j->target_ms >= j->c.min_ms + step) { j->pending_drop = 1; j->last_adapt = now; }
    }
    s = at(j, j->next_seq);
    if (s && j->c.servo_max_ppm && (j->hist & 1)) splice(j, s);
    if (j->pending_insert) {
        due = due_of(j, s ? s->ts : j->next_ts);
        if (now < due) return JB_NONE;
        j->pending_insert--;
        j->t0 += frame_us(j);
        j->st.adapt_up++;
        o->kind = JB_INSERT; o->seq = j->next_seq; o->ts = j->next_ts; o->due_us = due;
        return o->kind;
    }
    if (s) {
        due = due_of(j, s->ts);
        if (now < due) return JB_NONE;
        o->kind = JB_PACKET; o->seq = s->seq; o->ts = s->ts; o->data = s->data; o->len = s->len; o->due_us = due;
        if (j->c.servo_max_ppm) {
            servo_step(j, now);
            o->ppm = j->st.servo_ppm;
            j->last_ts = s->ts;
            j->last_due = due;
            servo_slew(j);
        }
        if (j->pending_drop) {
            j->pending_drop = 0;
            j->target_ms -= (unsigned)(frame_us(j) / 1000);
            j->t0 -= frame_us(j);
            j->st.adapt_down++;
            o->kind = JB_DROP;
        }
        s->used = 0;
        j->count--;
        j->next_seq++;
        j->next_ts = s->ts + j->frame_ts;
        j->hist = j->hist << 1 | 1u;
        /* learn the real timestamp step from two consecutive packets */
        nx = at(j, j->next_seq);
        if (nx) {
            uint32_t step = nx->ts - s->ts;
            if (step > 0 && step <= 8u * j->c.frame_ts && !j->c.servo_max_ppm) j->frame_ts = step;   /* a jump would teach a wrong step */
            j->next_ts = nx->ts;
        }
        return o->kind;
    }
    due = due_of(j, j->next_ts);
    if (now < due) return JB_NONE;
    if (j->count == 0) { j->state = ST_IDLE; j->idle_ts = j->next_ts; j->st.underruns++; return JB_NONE; }
    j->st.lost++;
    o->kind = JB_LOST; o->seq = j->next_seq; o->ts = j->next_ts; o->due_us = due;
    o->ppm = j->st.servo_ppm;
    servo_slew(j);
    j->next_seq++;
    j->next_ts += j->frame_ts;
    j->hist <<= 1;
    nx = at(j, j->next_seq);
    if (nx) { o->next = nx->data; o->next_len = nx->len; j->next_ts = nx->ts; }
    return o->kind;
}

unsigned jb_target_ms(const jb *j) { return j->target_ms; }
unsigned jb_depth(const jb *j) { return j->count; }
const struct jb_stats *jb_get_stats(const jb *j) { return &j->st; }

void jb_close(jb *j)
{
    if (!j) return;
    free(j->s);
    free(j->pool);
    free(j);
}
