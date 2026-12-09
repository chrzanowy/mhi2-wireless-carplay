/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Copyright (c) 2019 dsafa22 and 2014 Joakim Plate, modified by Florian Draschbacher,
 * All Rights Reserved.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 *=================================================================
 * modified by fduncanh 2021-23
 *
 * Ported from UxPlay lib/raop_ntp.c (https://github.com/FDH2/UxPlay) for airplayd, 2026: the offset filter of
 * raop_ntp_thread (RFC 5905 style dispersion and root distance over the last 8 samples, best sample by delay, exponential
 * smoothing) and the fixed remote epoch adjustment of raop_ntp_adjust_remote_timestamp_offset are kept; the thread, the
 * blocking receive, kernel timestamps, the socket and the logger are removed. Requests are asynchronous (a response is matched
 * to its request by t1 among the last 8 sent), and the receiver can also answer timing requests of the phone.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 * The full text of the GNU Lesser General Public License 2.1 is in airplayd/LICENSES/LGPL-2.1.txt.
 */
#include "timing.h"

#include <stdlib.h>
#include <string.h>

#define SECOND_IN_NSECS 1000000000ULL
#define RAOP_NTP_PHI_PPM 15e-6  /* 15 PPM */
#define RAOP_NTP_R_RHO 0.001    /* packet precision 1 ms */
#define RAOP_NTP_S_RHO 0.001    /* system clock precision 1 ms */
#define RAOP_NTP_MAX_DIST 1.5   /* maximum allowed distance 1.5 s */
#define RAOP_NTP_MAX_DISP 16.0  /* maximum dispersion 16 s */
#define RAOP_NTP_ALPHA 0.05     /* smoothing parameter */

uint64_t timing_ns_to_q32(uint64_t ns)
{
    uint64_t s = ns / SECOND_IN_NSECS, f = ns % SECOND_IN_NSECS;
    return s << 32 | ((f << 32) / SECOND_IN_NSECS);
}

uint64_t timing_q32_to_ns(uint64_t q) { return (q >> 32) * SECOND_IN_NSECS + (((q & 0xffffffffu) * SECOND_IN_NSECS) >> 32); }

static int64_t ns_to_q32s(int64_t ns)
{
    uint64_t m = ns < 0 ? (uint64_t)0 - (uint64_t)ns : (uint64_t)ns;
    int64_t q = (int64_t)timing_ns_to_q32(m);
    return ns < 0 ? -q : q;
}

/* signed difference of two Q32.32 stamps in seconds */
static double ntp_diff_to_seconds(uint64_t end, uint64_t start) { return (double)(int64_t)(end - start) / 4294967296.0; }

static int raop_ntp_compare(const void *av, const void *bv)
{
    double a = *(const double *)av, b = *(const double *)bv; /* the first field compared is delay (see sorted[] below) */
    return a < b ? -1 : a > b ? 1 : 0;
}

void timing_init(timing_client *t, unsigned burst, unsigned burst_gap_ms, unsigned interval_ms)
{
    memset(t, 0, sizeof *t);
    t->burst_left = burst ? burst : TIMING_SLOTS;
    t->burst_gap_ms = burst_gap_ms ? burst_gap_ms : 250;
    t->interval_ms = interval_ms ? interval_ms : 3000;
}

int timing_due(const timing_client *t, uint64_t now_ns) { return now_ns >= t->next_due_ns; }

static void put_be64(uint8_t *p, uint64_t v)
{
    int i;
    for (i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (56 - 8 * i));
}

static uint64_t get_be64(const uint8_t *p)
{
    uint64_t v = 0;
    int i;
    for (i = 0; i < 8; i++)
        v = v << 8 | p[i];
    return v;
}

void timing_request(timing_client *t, uint64_t now_ns, uint8_t pkt[TIMING_PKT])
{
    int pos = t->data_index;
    uint64_t t1 = timing_ns_to_q32(now_ns);
    memset(pkt, 0, TIMING_PKT);
    pkt[0] = 0x80;
    pkt[1] = 0xd2;
    pkt[3] = 0x07;
    put_be64(pkt + 24, t1);
    /* the slot is reused: its old sample leaves the window, the new one is valid only once answered */
    t->data[pos].t1_sent = t1;
    t->data[pos].t4 = 0;
    t->data_index = (pos + 1) % TIMING_SLOTS;
    t->sent++;
    if (t->burst_left)
        t->burst_left--;
    t->next_due_ns = now_ns + (uint64_t)(t->burst_left ? t->burst_gap_ms : t->interval_ms) * 1000000u;
}

/* raop_ntp_adjust_remote_timestamp_offset */
static uint64_t adjust_remote(timing_client *t, uint64_t raw, uint64_t local_q32)
{
    if (!t->have_fixed) {
        t->fixed_offset = local_q32 - raw; /* modulo 2^64: the phone's epoch may be far from ours */
        t->have_fixed = 1;
    }
    return raw + t->fixed_offset;
}

static void filter(timing_client *t, int pos, uint64_t t1, uint64_t t2, uint64_t t3, uint64_t t4)
{
    double inverse_two_pow_n[TIMING_SLOTS];
    struct { double delay, offset, dispersion; } sorted[TIMING_SLOTS];
    double total_time = ntp_diff_to_seconds(t4, t1), client_process_time = ntp_diff_to_seconds(t3, t2);
    double client_to_server = ntp_diff_to_seconds(t2, t1), server_to_client = ntp_diff_to_seconds(t3, t4);
    double raw_delay = total_time - client_process_time;
    int i, valid_count = 0, den = 1;
    for (i = 0; i < TIMING_SLOTS; i++) {
        den *= 2;
        inverse_two_pow_n[i] = 1.0 / (double)den;
    }
    if (raw_delay < RAOP_NTP_S_RHO)
        raw_delay = RAOP_NTP_S_RHO; /* per RFC 5905 */
    t->rtt_us[t->rtt_count % TIMING_SLOTS] = raw_delay > 4000.0 ? 4000000000u : (uint32_t)(raw_delay * 1e6);
    t->rtt_count++;
    t->data[pos].t4 = t4;
    t->data[pos].offset = (client_to_server + server_to_client) / 2.0;
    t->data[pos].delay = raw_delay;
    t->data[pos].dispersion = RAOP_NTP_R_RHO + RAOP_NTP_S_RHO + (RAOP_NTP_PHI_PPM * total_time);

    for (i = 0; i < TIMING_SLOTS; ++i) {
        double elapsed_seconds, aged_dispersion;
        if (t->data[i].delay == RAOP_NTP_MAX_DISP || t->data[i].t4 == 0)
            continue;
        elapsed_seconds = ntp_diff_to_seconds(t4, t->data[i].t4);
        aged_dispersion = t->data[i].dispersion + elapsed_seconds * RAOP_NTP_PHI_PPM;
        if (aged_dispersion >= RAOP_NTP_MAX_DISP) {
            t->data[i].dispersion = RAOP_NTP_MAX_DISP;
            continue;
        }
        t->data[i].dispersion = aged_dispersion;
        sorted[valid_count].delay = t->data[i].delay;
        sorted[valid_count].offset = t->data[i].offset;
        sorted[valid_count].dispersion = t->data[i].dispersion;
        valid_count++;
    }
    if (valid_count > 1)
        qsort(sorted, (size_t)valid_count, sizeof sorted[0], raop_ntp_compare);
    if (valid_count > 0) {
        double total_filter_dispersion = 0.0, root_distance;
        for (i = 0; i < valid_count; ++i)
            total_filter_dispersion += sorted[i].dispersion * inverse_two_pow_n[i];
        root_distance = total_filter_dispersion + (sorted[0].delay * 0.5);
        if (root_distance > RAOP_NTP_MAX_DIST) {
            t->synced = 0;
            t->sync_offset_ns = (int64_t)(sorted[0].offset * 1e9);
        } else {
            double offset;
            if (t->have_offset) {
                offset = (double)t->sync_offset_ns * 1e-9;
                offset = ((1.0 - RAOP_NTP_ALPHA) * offset) + (RAOP_NTP_ALPHA * sorted[0].offset);
            } else {
                offset = sorted[0].offset;
            }
            t->sync_offset_ns = (int64_t)(offset * 1e9);
            t->synced = 1;
        }
        t->client_time_received = 1;
        t->root_distance = root_distance;
        t->sync_delay = sorted[0].delay;
        t->have_offset = 1;
    }
}

int timing_on_packet(timing_client *t, const uint8_t *pkt, size_t n, uint64_t now_ns, uint8_t reply[TIMING_PKT])
{
    uint64_t t1, t2_raw, t3_raw, t2, t3, t4 = timing_ns_to_q32(now_ns);
    int i, pos0;
    if (n < TIMING_PKT)
        return -1;
    if (pkt[1] == 0xd2) { /* the phone asks us */
        memset(reply, 0, TIMING_PKT);
        reply[0] = 0x80;
        reply[1] = 0xd3;
        reply[3] = 0x07;
        memcpy(reply + 4, pkt + 4, 4);
        memcpy(reply + 8, pkt + 24, 8);
        put_be64(reply + 16, t4);
        put_be64(reply + 24, t4);
        t->answered++;
        return 1;
    }
    if (pkt[1] != 0xd3)
        return -1;
    t1 = get_be64(pkt + 8);
    t2_raw = get_be64(pkt + 16);
    t3_raw = get_be64(pkt + 24);
    /* a valid t1 is one of the last TIMING_SLOTS requests still unanswered (per RFC 5905 a t1 is used once) */
    pos0 = -1;
    for (i = 0; i < TIMING_SLOTS; i++)
        if (t->data[i].t1_sent && t->data[i].t1_sent == t1) {
            pos0 = i;
            break;
        }
    if (pos0 < 0) {
        t->bogus++;
        return -1;
    }
    for (i = 0; i < TIMING_SLOTS; i++)
        if (t->data[i].t3_recv == t3_raw && t3_raw) {
            t->duplicate++;
            return -1;
        }
    t->data[pos0].t1_sent = 0;
    t->data[pos0].t3_recv = t3_raw;
    t2 = adjust_remote(t, t2_raw, t4);
    t3 = adjust_remote(t, t3_raw, t4);
    t->received++;
    t->sent_at_rx = t->sent;
    filter(t, pos0, t1, t2, t3, t4);
    return 0;
}

int timing_remote_q32(const timing_client *t, uint64_t now_ns, uint64_t *q)
{
    if (!t->client_time_received)
        return -1;
    /* raw remote = adjusted remote - fixed_offset, all modulo 2^64 */
    *q = timing_ns_to_q32(now_ns) + (uint64_t)ns_to_q32s(t->sync_offset_ns) - t->fixed_offset;
    return 0;
}

int timing_offset_ns(const timing_client *t, uint64_t now_ns, int64_t *offset)
{
    uint64_t q;
    if (timing_remote_q32(t, now_ns, &q))
        return -1;
    *offset = (int64_t)(timing_q32_to_ns(q) - now_ns);
    return 0;
}
