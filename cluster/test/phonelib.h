/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Test-side helpers: an H.264 Annex B -> AVCC converter (access units + avcC record, as the phone sends them on stream 111) and
   the phone's record builder (screen_record_seal with the timestamp in header bytes 8..15). */
#ifndef CLUSTER_PHONELIB_H
#define CLUSTER_PHONELIB_H
#include <stddef.h>
#include <stdint.h>
#include "screen.h"

typedef struct h264_stream {
    uint8_t avcc[1024];
    size_t avcc_len;
    size_t n;            /* access units */
    uint8_t **au;        /* AVCC (4-byte big-endian lengths), without AUD/SPS/PPS */
    size_t *au_len;
    int *key;            /* an IDR slice is in the access unit */
} h264_stream;

/* Splits an Annex B file into access units (AUD, SPS or a slice with first_mb_in_slice == 0 after a slice starts a new one),
   takes the first SPS/PPS into an avcC (NAL length 4). 0 or -1 with err filled. */
int  h264_load(const char *path, h264_stream *s, char *err, size_t errcap);
void h264_free(h264_stream *s);

/* Builds one record: 128-byte header (opcode at 4, ntp LE at 8..15, rest zero), sealed for opcode 0. Returns the length or < 0. */
int phone_record(screen_dir *d, unsigned opcode, uint64_t ntp, const uint8_t *body, size_t len, uint8_t *out, size_t cap);
/* 30 fps on the NTP 32.32 scale */
#define PHONE_NTP_STEP (((uint64_t)1 << 32) / 30u)
int hex_key(const char *hex, uint8_t key[32]);
#endif
