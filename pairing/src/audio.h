/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Packet codec of the CarPlay audio data stream (UDP), as LIVI (livi-audio/src/stream.rs) and xcertplay (airplay/AudioStream.kt,
   MicrophonePacketizer.kt) put it on the wire, and as the phone-side sender in harbour-sailplay documents it:
       [RTP header, 12 bytes, clear][ciphertext][Poly1305 tag, 16][nonce counter, 8 bytes little endian]
   ChaCha20-Poly1305 (RFC 8439), key = the stream key (pair_derive_datastream_keys read_key for what the phone sends, write_key for
   what we send), nonce = 4 zero bytes | the 8 counter bytes, AAD = RTP header bytes 4..11 (timestamp and SSRC, not the first 4).
   The counter rises by one per packet and is independent of the RTP sequence number. */
#ifndef PAIR_AUDIO_H
#define PAIR_AUDIO_H
#include <stddef.h> /* before <stdint.h>: the QNX 6.5 headers need this order */
#include <stdint.h>
#define AUDIO_RTP_HDR 12
#define AUDIO_TAG 16
#define AUDIO_TAIL 24      /* tag + counter */
enum { AUDIO_OK = 0, AUDIO_E_SHORT = -1, AUDIO_E_TAG = -2, AUDIO_E_SPACE = -3, AUDIO_E_REPLAY = -4, AUDIO_E_OLD = -5 };
/* Decrypt a received datagram: out receives the RTP header followed by the plaintext payload (n - 24 bytes). *outlen = n - 24. */
int audio_pkt_open(const uint8_t key[32], const uint8_t *pkt, size_t n, uint8_t *out, size_t cap, size_t *outlen);
/* The nonce counter of a datagram (its last 8 bytes, little endian; unauthenticated until audio_pkt_open accepted the packet).
   AUDIO_OK or AUDIO_E_SHORT. */
int audio_pkt_counter(const uint8_t *pkt, size_t n, uint64_t *ctr);

/* Anti-replay window over the authenticated nonce counter (as RFC 4303 3.4.3): the highest counter seen and a bitmap of the
   AUDIO_REPLAY_WINDOW counters below it. Usage per received datagram: audio_replay_check (cheap, before the decryption), then
   audio_pkt_open, and audio_replay_mark only for a packet whose tag was good, so forged counters never move the window.
   Zero-initialise (memset) before the first packet. */
#define AUDIO_REPLAY_WINDOW 256
struct audio_replay {
    uint64_t top;                                  /* highest counter marked */
    uint64_t bits[AUDIO_REPLAY_WINDOW / 64];       /* bit (c % WINDOW) = counter c in (top - WINDOW, top] seen */
    int any;                                       /* something marked */
};
/* AUDIO_OK (new), AUDIO_E_REPLAY (seen already) or AUDIO_E_OLD (top - ctr >= AUDIO_REPLAY_WINDOW, cannot be told apart) */
int audio_replay_check(const struct audio_replay *w, uint64_t ctr);
void audio_replay_mark(struct audio_replay *w, uint64_t ctr);

/* Build a datagram: hdr is the 12-byte RTP header, payload the plaintext (one raw AAC access unit or one Opus packet).
   Returns the datagram length or a negative code; out needs AUDIO_RTP_HDR + len + AUDIO_TAIL bytes. */
int audio_pkt_seal(const uint8_t key[32], const uint8_t hdr[AUDIO_RTP_HDR], const uint8_t *payload, size_t len, uint64_t counter,
                   uint8_t *out, size_t cap);
/* Microphone (what we send): plaintext of at most AUDIO_MIC_MAX_PLAIN bytes per datagram, whole PCM frames only (luka-dev docs:
   1416, so a datagram is at most 1452). hdr is the running RTP header (in/out): every fragment takes the current header, then the
   sequence number (bytes 2..3, big endian) rises by one and the timestamp (bytes 4..7, big endian) by the fragment's frame count.
   *counter rises by one per sealed datagram, also when emit fails (a nonce is never reused). frame_bytes = bytes of one PCM frame
   (all channels). Returns the number of datagrams sent or a negative code; emit returning non-zero stops the loop with that value. */
#define AUDIO_MIC_MAX_PLAIN 1416
typedef int (*audio_emit_fn)(void *ctx, const uint8_t *pkt, size_t n);
int audio_mic_send(const uint8_t key[32], uint8_t hdr[AUDIO_RTP_HDR], const uint8_t *pcm, size_t len, size_t frame_bytes,
                   uint64_t *counter, audio_emit_fn emit, void *ctx);
#endif
