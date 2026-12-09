/* SPDX-License-Identifier: GPL-3.0-or-later */
/* RTP header fields (RFC 3550), big endian, and the monotonic clock of the relay. Header only. */
#ifndef AUDIO_RTP_H
#define AUDIO_RTP_H
#include <stdint.h>
#include <time.h>

static inline unsigned rtp_version(const uint8_t *h) { return h[0] >> 6; }
static inline unsigned rtp_pt(const uint8_t *h) { return h[1] & 0x7fu; }
static inline uint16_t rtp_seq(const uint8_t *h) { return (uint16_t)((unsigned)h[2] << 8 | h[3]); }
static inline uint32_t rtp_ts(const uint8_t *h)
{ return (uint32_t)h[4] << 24 | (uint32_t)h[5] << 16 | (uint32_t)h[6] << 8 | h[7]; }
static inline uint32_t rtp_ssrc(const uint8_t *h)
{ return (uint32_t)h[8] << 24 | (uint32_t)h[9] << 16 | (uint32_t)h[10] << 8 | h[11]; }
#define AUDIO_RTP_HDR_LEN 12
/* version 2, no padding/extension/CSRC */
static inline void rtp_put(uint8_t *h, int marker, unsigned pt, uint16_t seq, uint32_t ts, uint32_t ssrc)
{
    h[0] = 0x80; h[1] = (uint8_t)((marker ? 0x80u : 0u) | (pt & 0x7fu));
    h[2] = (uint8_t)(seq >> 8); h[3] = (uint8_t)seq;
    h[4] = (uint8_t)(ts >> 24); h[5] = (uint8_t)(ts >> 16); h[6] = (uint8_t)(ts >> 8); h[7] = (uint8_t)ts;
    h[8] = (uint8_t)(ssrc >> 24); h[9] = (uint8_t)(ssrc >> 16); h[10] = (uint8_t)(ssrc >> 8); h[11] = (uint8_t)ssrc;
}
/* microseconds of CLOCK_MONOTONIC (QNX 6.5 and POSIX hosts) */
static inline int64_t audio_now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}
#endif
