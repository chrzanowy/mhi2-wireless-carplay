/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Screen data stream (types 110 main screen, 111 alt screen / cluster) over TCP, and the streamConnectionID check.
   Wire layout as the luka-dev docs describe it (STOCK210_MEDIA_CRYPTO_ABI.md; their receiver decoded real iPhone video with it):
       [header, 128 bytes, clear][body]
   header: bodySize u32 LE at 0 (the body length on the wire, tag included), opcode byte at 4 (0 frame, 1 VideoConfig, 2 KeepAlive),
   flags at 6, timestamp 8..15, the rest as the phone sends it. Only opcode 0 is encrypted: body = ciphertext || tag(16),
   ChaCha20-Poly1305, key = pair_derive_datastream_keys(verify secret, streamConnectionID).read_key, nonce = 4 zero bytes || 64-bit LE
   counter from 0 (advanced only when a frame opened), AAD = the whole 128-byte header as received. Opcodes 1 and 2 are clear;
   any other opcode is refused (SCREEN_E_OPCODE).
   Each stream (110, 111) has its own connection id, key and counter. Cross-checked with xcertplay as ported in PlayPort
   (ScreenStream.kt, GPL-3.0: one opcode byte; known answer W_SC_REC). Unlike there, a frame body shorter than the tag is refused
   (SCREEN_E_LEN) instead of passing as clear text: it could not be authenticated (review B-S2). */
#ifndef PAIR_SCREEN_H
#define PAIR_SCREEN_H
#include <stddef.h> /* before <stdint.h>: the QNX 6.5 headers need this order */
#include <stdint.h>
#define SCREEN_HDR 128
#define SCREEN_TAG 16
#define SCREEN_MAX_BODY (16u * 1024u * 1024u)
enum { SCREEN_OP_FRAME = 0, SCREEN_OP_CONFIG = 1, SCREEN_OP_KEEPALIVE = 2 };
enum { SCREEN_OK = 0, SCREEN_NEED_MORE = 1, SCREEN_E_LEN = -1, SCREEN_E_TAG = -2, SCREEN_E_SPACE = -3, SCREEN_E_OPCODE = -4 };
typedef struct { uint8_t key[32]; uint64_t counter; } screen_dir;
void screen_dir_init(screen_dir *d, const uint8_t key[32]);
/* How long the next record is: SCREEN_OK with *total = 128 + bodySize, SCREEN_NEED_MORE (fewer than 128 bytes), SCREEN_E_LEN (body
   above SCREEN_MAX_BODY). */
int screen_record_len(const uint8_t *buf, size_t avail, size_t *total);
/* Open one whole record (n = 128 + bodySize). body_out gets the plaintext body (opcode 0) or the clear body (others).
   A bad tag returns SCREEN_E_TAG and leaves the counter as it was (the caller ends the stream). An opcode other than 0, 1 and 2
   returns SCREEN_E_OPCODE (*opcode set, nothing copied, counter unchanged): such a record may be sealed with a nonce we cannot
   account for, so the caller ends the stream too. */
int screen_record_open(screen_dir *d, const uint8_t *rec, size_t n, uint8_t *body_out, size_t cap, size_t *bodylen, unsigned *opcode);
/* Build a record (test peer / symmetry): hdr is copied, bodySize is written into it; opcode 0 is sealed. Returns the record length. */
int screen_record_seal(screen_dir *d, const uint8_t hdr[SCREEN_HDR], const uint8_t *body, size_t len, uint8_t *out, size_t cap);

/* streamConnectionID (and the data stream's seed, which derives its keys the same way) per control connection: 0 is refused, and
   so is any id seen before on it (a reused id would reuse the key and the nonce sequence, ours on the microphone uplink too). The
   history is never overwritten: once STREAM_ID_HISTORY ids were taken, further SETUPs are refused (a phone uses a handful). */
#define STREAM_ID_HISTORY 256
typedef struct { uint64_t ids[STREAM_ID_HISTORY]; unsigned n, next; } stream_id_hist;
enum { STREAM_ID_OK = 0, STREAM_ID_ZERO = -1, STREAM_ID_REUSED = -2, STREAM_ID_FULL = -3 };
void stream_id_init(stream_id_hist *h);
int  stream_id_accept(stream_id_hist *h, uint64_t id);
/* same, 0 allowed (the data stream seed) */
int  stream_id_accept_seed(stream_id_hist *h, uint64_t id);
#endif
