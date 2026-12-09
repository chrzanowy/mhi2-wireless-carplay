/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Helpers of the audio host tests: elementary stream readers (ADTS, Ogg Opus), an Ogg Opus writer, the fake phone's packetiser,
   loopback UDP, and a PCM comparison (best lag, SNR). */
#ifndef AUDIO_TESTLIB_H
#define AUDIO_TESTLIB_H
#include <stddef.h> /* before <stdint.h>: the QNX 6.5 headers need this order */
#include <stdint.h>

struct pkts { uint8_t *buf; size_t *off, *len; size_t n, cap, used, bufcap; };
void pkts_free(struct pkts *p);
int  pkts_add(struct pkts *p, const uint8_t *d, size_t n);
int  read_adts(const char *path, struct pkts *out);         /* raw access units (ADTS headers removed) */
int  read_ogg_opus(const char *path, struct pkts *out);     /* audio packets (OpusHead and OpusTags skipped) */
/* Ogg Opus file of the given packets (frames per packet at 48 kHz for the granule positions; pre-skip in 48 kHz samples). */
int  write_ogg_opus(const char *path, unsigned input_rate, unsigned channels, unsigned preskip, const struct pkts *p, unsigned frames48);

/* the phone's datagram: RTP (version 2, pt, seq, ts, ssrc) + sealed payload */
int  phone_seal(const uint8_t key[32], unsigned pt, uint16_t seq, uint32_t ts, uint32_t ssrc, const uint8_t *pl, size_t n,
                uint64_t counter, uint8_t *out, size_t cap);

int  udp_open_loopback(unsigned *port);   /* bound to 127.0.0.1 (port 0 = any; the bound port is returned) */
int  udp_send_loopback(int fd, unsigned port, const uint8_t *d, size_t n);
long udp_recv_wait(int fd, uint8_t *d, size_t cap, int timeout_ms);

struct cmp_result { long lag; double snr_db; size_t frames_a, frames_b, overlap; };
/* Compare b against reference a (same channel count): best lag of b relative to a within +-maxlag frames, then SNR over the
   overlap (edge frames skipped). */
int  pcm_compare(const int16_t *a, size_t fa, const int16_t *b, size_t fb, unsigned ch, long maxlag, size_t edge, struct cmp_result *r);
int  hex_key_file(const char *path, uint8_t key[32]);
#endif
