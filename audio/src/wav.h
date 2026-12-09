/* SPDX-License-Identifier: GPL-3.0-or-later */
/* 16-bit PCM WAV files (RIFF, little endian on disk on every host). Used by the WAV sink, the host microphone source and the tests. */
#ifndef AUDIO_WAV_H
#define AUDIO_WAV_H
#include <stddef.h> /* before <stdint.h>: the QNX 6.5 headers need this order */
#include <stdint.h>
#include <stdio.h>

typedef struct {
    FILE *f;
    unsigned rate, channels;
    uint64_t frames;
} wav_writer;

int  wav_writer_open(wav_writer *w, const char *path, unsigned rate, unsigned channels);   /* 0 or -1 */
int  wav_writer_put(wav_writer *w, const int16_t *pcm, size_t frames);                     /* interleaved, native order */
int  wav_writer_close(wav_writer *w);                                                      /* patches the sizes */

typedef struct {
    FILE *f;
    unsigned rate, channels;
    uint64_t frames_left;
} wav_reader;

int  wav_reader_open(wav_reader *r, const char *path);           /* PCM 16-bit only; 0 or -1 */
long wav_reader_get(wav_reader *r, int16_t *pcm, size_t frames);  /* frames read, 0 at the end, -1 on error */
void wav_reader_close(wav_reader *r);
/* Whole file into a malloc'ed buffer (caller frees). 0 or -1. */
int  wav_read_all(const char *path, int16_t **pcm, size_t *frames, unsigned *rate, unsigned *channels);
#endif
