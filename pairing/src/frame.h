/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Encrypted channel framing used after pair-verify (HomeKit-style): [length, 2 bytes little endian][ciphertext][tag, 16 bytes],
   AAD = the two length bytes, nonce = 4 zero bytes || 64-bit little-endian frame counter (one counter per direction),
   at most 0x4000 plaintext bytes per frame (LIVI control_cipher.rs MAX_PAYLOAD and xcertplay ControlCipher.kt MAX_PAYLOAD agree; the
   HomeKit accessory protocol itself says 1024, available through frame_dir_set_max). A CarPlay receiver writes records of at most
   1024 bytes and accepts up to 16 KiB (luka-dev docs, a receiver a real iPhone accepted): call frame_dir_set_max(FRAME_HAP_MAX_PLAIN)
   on our write directions (control and events) and keep the default on the read directions. */
#ifndef PAIR_FRAME_H
#define PAIR_FRAME_H
#include <stddef.h> /* before <stdint.h>: the QNX 6.5 headers need this order */
#include <stdint.h>
#define FRAME_MAX_PLAIN 0x4000
#define FRAME_HAP_MAX_PLAIN 1024
#define FRAME_OVERHEAD 18
typedef struct { uint8_t key[32]; uint64_t counter; size_t max_plain; } frame_dir;
enum { FRAME_OK = 0, FRAME_NEED_MORE = 1, FRAME_BAD_LEN = -1, FRAME_BAD_TAG = -2, FRAME_SPACE = -3 };
void frame_dir_init(frame_dir *d, const uint8_t key[32]);
void frame_dir_set_max(frame_dir *d, size_t max_plain);   /* 1..FRAME_MAX_PLAIN, default FRAME_MAX_PLAIN */
/* One frame (n <= FRAME_MAX_PLAIN). out needs n + FRAME_OVERHEAD. Returns the frame length or a negative code. */
int  frame_seal(frame_dir *d, const uint8_t *in, size_t n, uint8_t *out, size_t cap);
/* Splits any amount of data into frames; returns total bytes written or negative. */
long frame_seal_stream(frame_dir *d, const uint8_t *in, size_t n, uint8_t *out, size_t cap);
/* Reads the next frame from buf[0..avail): FRAME_OK with *consumed and *outlen, FRAME_NEED_MORE, or an error (a bad tag is fatal for the
   channel: the counter is not advanced). Lengths above the direction's maximum are refused. */
int  frame_open(frame_dir *d, const uint8_t *buf, size_t avail, uint8_t *out, size_t cap, size_t *consumed, size_t *outlen);
#endif
