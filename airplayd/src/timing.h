/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* NTP-style timing client of the AirPlay receiver (the phone runs the timing server on the port it sends in the session SETUP;
 * the receiver asks it). Packets are 32 bytes: [0x80][0xd2 request | 0xd3 response][0x00 0x07][...], request: our send time
 * (t1) at 24; response: t1 echoed at 8, the phone's receive time t2 at 16, its send time t3 at 24. Timestamps are NTP Q32.32.
 * The offset filter is a port of UxPlay lib/raop_ntp.c (LGPL-2.1-or-later, see timing.c) without its thread, socket and logger:
 * the caller owns the UDP socket and the clock and drives timing_* from its poll loop.
 * Our own clock: CLOCK_MONOTONIC in nanoseconds (passed in by the caller), written as Q32.32 seconds. */
#ifndef AP_TIMING_H
#define AP_TIMING_H
#include <stddef.h>
#include <stdint.h>

#define TIMING_PKT 32
#define TIMING_SLOTS 8

typedef struct {
    struct {
        uint64_t t4;          /* Q32.32 local arrival time of the response; 0 = no sample */
        double dispersion, delay, offset;
        uint64_t t1_sent, t3_recv;
    } data[TIMING_SLOTS];
    int data_index;
    int have_fixed;
    uint64_t fixed_offset;    /* Q32.32 modulo 2^64: local - remote at the first response (keeps the numbers small) */
    int have_offset, synced, client_time_received;
    int64_t sync_offset_ns;   /* adjusted remote - local */
    double sync_delay, root_distance;
    unsigned sent, received, bogus, duplicate, answered;
    unsigned sent_at_rx;      /* sent when the last valid response came: sent - sent_at_rx = requests unanswered in a row */
    unsigned burst_left, burst_gap_ms, interval_ms;
    uint64_t next_due_ns;
    uint32_t rtt_us[TIMING_SLOTS]; /* raw delay (round trip less the phone's own time) of the last responses, a ring: response k */
    unsigned rtt_count;            /* is at rtt_us[k % TIMING_SLOTS]; rtt_count = responses so far (statistics) */
} timing_client;

/* burst: requests at burst_gap_ms intervals first, then every interval_ms (0 = defaults 8 / 250 / 3000, as UxPlay). */
void timing_init(timing_client *t, unsigned burst, unsigned burst_gap_ms, unsigned interval_ms);
uint64_t timing_ns_to_q32(uint64_t ns);
uint64_t timing_q32_to_ns(uint64_t q);
/* 1 when a request is due at now_ns. */
int timing_due(const timing_client *t, uint64_t now_ns);
/* Builds the next request into pkt (32 bytes) and schedules the one after it. */
void timing_request(timing_client *t, uint64_t now_ns, uint8_t pkt[TIMING_PKT]);
/* A datagram arrived at now_ns. Response (0xd3): updates the filter; returns 0. Request from the phone (0xd2): fills reply with
   our answer and returns 1. Anything else (short, unknown type, unknown t1, duplicate t3): returns -1. */
int timing_on_packet(timing_client *t, const uint8_t *pkt, size_t n, uint64_t now_ns, uint8_t reply[TIMING_PKT]);
/* Offset of the phone's clock (as nanoseconds of its NTP time) against our monotonic nanoseconds at now_ns; -1 before the
   first valid response. */
int timing_offset_ns(const timing_client *t, uint64_t now_ns, int64_t *offset);
/* The phone's NTP clock (Q32.32, its own epoch) at our time now_ns; -1 before the first valid response. */
int timing_remote_q32(const timing_client *t, uint64_t now_ns, uint64_t *q);
#endif
